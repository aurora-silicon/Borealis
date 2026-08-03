#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a strictly read-only AppleNvme audit RAM disk from an existing Arm64
# WinPE boot.wim. The repair/install/BCD helpers are intentionally omitted.
set -euo pipefail
script_dir=${0:A:h}
project_dir=${script_dir:h}
base_wim=${BASE_WINPE_WIM:?set BASE_WINPE_WIM to the trusted Arm64 boot.wim}
stage=${APPLE_NVME_INTERNAL_STAGE:?set APPLE_NVME_INTERNAL_STAGE to the sealed internal-boot stage}
output=${1:-$project_dir/build/j414s-ans-audit-winpe}
output=${output:A}
action=$project_dir/integration/hardware/m2-pro/ans-nvme/internal-winpe-audit.cmd
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/internal-winpeshl.ini
boot_wim=$output/boot.wim
ramdisk=$output/j414s-ans-audit-winpe.img
for input in "$base_wim" "$stage/NTASI-APPLE-NVME-STAGE.TAG" \
    "$stage/SHA256SUMS.txt" "$stage/package/AppleNvme.inf" \
    "$stage/package/AppleNvme.sys" "$stage/package/AppleNvme.cat" \
    "$stage/package/BUILD-MODE.txt" "$action" "$shell" \
    "$script_dir/build-winpe-fat-ramdisk.sh"; do
    [[ -f $input ]] || { print -u2 "missing ANS audit input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite ANS audit output: $output"; exit 2; }
grep -Fxq 'mode=internal-boot' "$stage/package/BUILD-MODE.txt" || {
    print -u2 'AppleNvme stage is not internal-boot'; exit 3
}
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing to embed private key material'; exit 3
fi
(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
mkdir -p "$output/runtime"
cp -c "$base_wim" "$boot_wim"
python3 - "$action" "$output/runtime/aurora-ans-internal.cmd" \
    "$shell" "$output/runtime/winpeshl.ini" <<'PY'
from pathlib import Path
import sys
for source, destination in zip(sys.argv[1::2], sys.argv[2::2]):
    text = Path(source).read_text(encoding="utf-8").replace("\r\n", "\n")
    Path(destination).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY
{
    print -r -- "add '$stage/NTASI-APPLE-NVME-STAGE.TAG' '\\NTASI-APPLE-NVME-STAGE.TAG'"
    print -r -- "add '$stage/package' '\\package'"
    print -r -- "add '$output/runtime/aurora-ans-internal.cmd' '\\Windows\\System32\\aurora-ans-internal.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
} | wimlib-imagex update "$boot_wim" 2 --check >/dev/null
wimlib-imagex verify "$boot_wim" >"$output/wim-verify.txt"
verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 NTASI-APPLE-NVME-STAGE.TAG \
    package/AppleNvme.inf package/AppleNvme.sys package/AppleNvme.cat \
    package/BUILD-MODE.txt Windows/System32/aurora-ans-internal.cmd \
    Windows/System32/winpeshl.ini --preserve-dir-structure \
    --dest-dir="$verify" >/dev/null
for member in package/AppleNvme.inf package/AppleNvme.sys \
    package/AppleNvme.cat package/BUILD-MODE.txt; do
    [[ $(shasum -a 256 "$verify/$member" | awk '{print $1}') == \
       $(shasum -a 256 "$stage/$member" | awk '{print $1}') ]]
done
grep -Fq 'drvload.exe "%STAGE%package\AppleNvme.inf"' \
    "$verify/Windows/System32/aurora-ans-internal.cmd"
! grep -Fq 'APPLY-CONFIRMED' "$verify/Windows/System32/aurora-ans-internal.cmd"
! wimlib-imagex dir "$boot_wim" 2 --path=prepare-apple-nvme-internal-boot.cmd >/dev/null 2>&1
"$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk"
python3 - "$base_wim" "$stage" "$boot_wim" "$ramdisk" "$output/MANIFEST.json" <<'PY'
import hashlib, json, sys
from pathlib import Path
base, stage, boot, ramdisk, manifest = map(Path, sys.argv[1:])
def record(path):
    data = path.read_bytes()
    return {"path": str(path.resolve()), "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
payload = {
    "schema_version": 1,
    "workflow": "aurora.j414s.ans-internal-winpe.audit.v1",
    "hardware_touched": False,
    "automatic_internal_storage_writes": False,
    "repair_tools_embedded": False,
    "base_wim": record(base), "boot_wim": record(boot), "ramdisk": record(ramdisk),
    "driver": {name: record(stage / name) for name in (
        "package/AppleNvme.inf", "package/AppleNvme.sys", "package/AppleNvme.cat", "package/BUILD-MODE.txt")},
}
manifest.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n")
PY
print "J414s read-only ANS audit WinPE: $output"
shasum -a 256 "$ramdisk" "$output/MANIFEST.json"
