#!/bin/zsh
# SPDX-License-Identifier: MIT
# Inject the internal-boot AppleNvme stage into a WinPE WIM and package it as
# a Mu appended FAT ramdisk. This is host-only and never touches hardware.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_wim=${BASE_WINPE_WIM:?set BASE_WINPE_WIM to the trusted J414s boot.wim}
stage=${APPLE_NVME_INTERNAL_STAGE:?set APPLE_NVME_INTERNAL_STAGE to the sealed internal-boot stage}
output=${1:-$project_dir/build/j414s-ans-internal-winpe}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/j414s-ans-internal-winpe.img
action=$project_dir/integration/hardware/m2-pro/ans-nvme/internal-winpe.cmd
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/internal-winpeshl.ini
prepare_source=$project_dir/integration/qemu/nvme/prepare-apple-nvme-internal-boot.cmd
qualified_bcd_source=$project_dir/integration/qemu/nvme/set-qualified-ans-bcd.ps1

required=(
    "$base_wim"
    "$stage/NTASI-APPLE-NVME-STAGE.TAG"
    "$stage/SHA256SUMS.txt"
    "$stage/package/AppleNvme.inf"
    "$stage/package/AppleNvme.sys"
    "$stage/package/AppleNvme.cat"
    "$stage/package/BUILD-MODE.txt"
    "$stage/tools/infverif.exe"
    "$stage/install-apple-nvme-offline.cmd"
    "$prepare_source"
    "$qualified_bcd_source"
    "$action"
    "$shell"
    "$script_dir/build-winpe-fat-ramdisk.sh"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing ANS WinPE input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite ANS WinPE output: $output"; exit 2; }
for command_name in wimlib-imagex shasum python3; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
grep -Fxq 'mode=internal-boot' "$stage/package/BUILD-MODE.txt" || {
    print -u2 'AppleNvme stage is not an internal-boot build'; exit 3
}
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing to embed private key material in WinPE'; exit 3
fi
(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null) || {
    print -u2 'AppleNvme stage hash verification failed'; exit 3
}

mkdir -p "$output"
cp -c "$base_wim" "$boot_wim"
wimlib-imagex dir "$boot_wim" 2 \
    --path=Windows/System32/WindowsPowerShell/v1.0/powershell.exe >/dev/null || {
    print -u2 'base WinPE index 2 lacks PowerShell required for qualified BCD repair'
    exit 3
}
runtime=$output/runtime
mkdir -p "$runtime"
python3 - "$action" "$runtime/aurora-ans-internal.cmd" \
    "$shell" "$runtime/winpeshl.ini" <<'PY'
from pathlib import Path
import sys
for source, destination in zip(sys.argv[1::2], sys.argv[2::2]):
    text = Path(source).read_text(encoding="utf-8").replace("\r\n", "\n")
    Path(destination).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY
wim_commands=$output/wim-update.txt
{
    print -r -- "add '$stage/NTASI-APPLE-NVME-STAGE.TAG' '\\NTASI-APPLE-NVME-STAGE.TAG'"
    print -r -- "add '$stage/package' '\\package'"
    print -r -- "add '$stage/tools' '\\tools'"
    print -r -- "add '$stage/install-apple-nvme-offline.cmd' '\\install-apple-nvme-offline.cmd'"
    print -r -- "add '$prepare_source' '\\prepare-apple-nvme-internal-boot.cmd'"
    print -r -- "add '$qualified_bcd_source' '\\set-qualified-ans-bcd.ps1'"
    print -r -- "add '$runtime/aurora-ans-internal.cmd' '\\Windows\\System32\\aurora-ans-internal.cmd'"
    print -r -- "add '$runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 \
    NTASI-APPLE-NVME-STAGE.TAG \
    package/AppleNvme.inf package/AppleNvme.sys package/AppleNvme.cat \
    package/BUILD-MODE.txt tools/infverif.exe \
    install-apple-nvme-offline.cmd prepare-apple-nvme-internal-boot.cmd \
    set-qualified-ans-bcd.ps1 \
    Windows/System32/aurora-ans-internal.cmd Windows/System32/winpeshl.ini \
    --dest-dir="$verify" >/dev/null
for member in \
    package/AppleNvme.inf package/AppleNvme.sys package/AppleNvme.cat \
    package/BUILD-MODE.txt tools/infverif.exe \
    install-apple-nvme-offline.cmd; do
    [[ $(shasum -a 256 "$verify/$member" | awk '{print $1}') == \
       $(shasum -a 256 "$stage/$member" | awk '{print $1}') ]] || {
        print -u2 "WIM readback mismatch: $member"; exit 3
    }
done
[[ $(shasum -a 256 "$verify/prepare-apple-nvme-internal-boot.cmd" | awk '{print $1}') == \
   $(shasum -a 256 "$prepare_source" | awk '{print $1}') ]]
[[ $(shasum -a 256 "$verify/set-qualified-ans-bcd.ps1" | awk '{print $1}') == \
   $(shasum -a 256 "$qualified_bcd_source" | awk '{print $1}') ]]
grep -Fq 'drvload.exe "%STAGE%package\AppleNvme.inf"' \
    "$verify/Windows/System32/aurora-ans-internal.cmd"
grep -Fq 'APPLY-CONFIRMED' "$verify/Windows/System32/aurora-ans-internal.cmd"

"$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk"
python3 - "$base_wim" "$stage" "$boot_wim" "$ramdisk" "$prepare_source" \
    "$qualified_bcd_source" "$output/MANIFEST.json" <<'PY'
import hashlib
import json
from pathlib import Path
import sys

base_wim, stage, boot_wim, ramdisk, prepare, qualified_bcd, manifest = map(Path, sys.argv[1:])

def record(path: Path) -> dict[str, object]:
    data = path.read_bytes()
    return {"path": str(path.resolve()), "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}

stage_members = {}
for relative in (
    "NTASI-APPLE-NVME-STAGE.TAG", "SHA256SUMS.txt",
    "package/AppleNvme.inf", "package/AppleNvme.sys", "package/AppleNvme.cat",
    "package/BUILD-MODE.txt", "tools/infverif.exe",
    "install-apple-nvme-offline.cmd",
):
    stage_members[relative] = record(stage / relative)

payload = {
    "schema_version": 1,
    "workflow": "aurora.j414s.ans-internal-winpe.v1",
    "hardware_touched": False,
    "private_keys_embedded": False,
    "automatic_internal_storage_writes": False,
    "apply_gate": "APPLY-CONFIRMED",
    "base_wim": record(base_wim),
    "boot_wim": record(boot_wim),
    "ramdisk": record(ramdisk),
    "stage_members": stage_members,
    "workflow_sources": {
        "prepare-apple-nvme-internal-boot.cmd": record(prepare),
        "set-qualified-ans-bcd.ps1": record(qualified_bcd),
    },
}
manifest.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
PY

print "J414s internal ANS WinPE ready: $output"
print "Launch inputs:"
print "  --winpe-image $ramdisk"
print "  --winpe-image-sha256 $(shasum -a 256 "$ramdisk" | awk '{print $1}')"
