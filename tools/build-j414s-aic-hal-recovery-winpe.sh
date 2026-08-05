#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a guarded offline HAL-extension recovery WinPE image.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_wim=${BASE_WINPE_WIM:-$project_dir/build/j414s-ans-audit-winpe-v11/boot.wim}
base_ramdisk=${BASE_WINPE_RAMDISK:-$project_dir/build/j414s-ans-audit-winpe-v11/j414s-ans-audit-winpe.img}
setup_tree=${WINDOWS_SETUP_TREE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon/build/vm/hvf-aic3-driver/iso-tree}
windows_install_wim=${WINDOWS_INSTALL_WIM:-$setup_tree/sources/install.wim}
recovery_hal=${RECOVERY_HAL:-$project_dir/build/j414s-aic-hal-recovery-winpe-v1/wim-readback/recovery/HalExtAppleInterruptController.dll}
recovery_certs=${RECOVERY_CERT_DIR:-$project_dir/build/apple-nvme-internal-boot-stage-v6-0.23.0.0/certs}
readgate=${RECOVERY_READGATE:-$project_dir/build/j414s-aic-hal-recovery-winpe-v14/wim-readback/readgate/aurora-readgate.exe}
readgate_sha256=${RECOVERY_READGATE_SHA256:-0d8d978010c6d66260c1b464975e902781082c15146468a30bf3736ba620f73f}
output=${1:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
action=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-recovery.cmd
hold=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-recovery-hold
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-recovery-winpeshl.ini

required=(
    "$base_wim" "$base_ramdisk" "$setup_tree/efi/boot/bootaa64.efi"
    "$setup_tree/efi/microsoft/boot/bcd" "$setup_tree/boot/boot.sdi"
    "$windows_install_wim"
    "$recovery_hal" "$readgate"
    "$recovery_certs/OEM_Root_CA_2017.cer"
    "$recovery_certs/OEM_Intermediate_Cert_2017.cer"
    "$recovery_certs/OEM_Test_Cert_2017.cer" "$action" "$hold" "$shell"
    "$script_dir/build-winpe-fat-ramdisk.sh"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing recovery input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite recovery output: $output"; exit 2; }
for command_name in wimlib-imagex shasum python3 hdiutil; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done

[[ $(shasum -a 256 "$recovery_hal" | awk '{print $1}') == \
    1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35 ]] || {
    print -u2 'recovery HAL is not the known-good baseline'; exit 3
}
[[ $(shasum -a 256 "$readgate" | awk '{print $1}') == $readgate_sha256 ]] || {
    print -u2 'recovery read gate does not match the pinned hardware-proven binary'; exit 3
}
mkdir -p "$output/runtime" "$output/recovery" "$output/readgate" "$output/certs"

# The v11 audit RAM disk is the hardware-proven WinPE boot contract that
# successfully loaded this test-signed AppleNvme package and enumerated the
# exact internal ANS GPT.  The mutable setup-tree BCD currently lacks that
# code-integrity policy and leaves NTAS2003 at CM_PROB_UNSIGNED_DRIVER with
# STATUS_INVALID_IMAGE_HASH.  Extract the proven BCD read-only and pin its
# digest rather than silently inheriting whichever setup BCD happens to exist.
bcd_device=
cleanup_bcd_mount() {
    [[ -z $bcd_device ]] || hdiutil detach "$bcd_device" >/dev/null 2>&1 || true
}
trap cleanup_bcd_mount EXIT
bcd_plist=$output/runtime/base-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$base_ramdisk" > "$bcd_plist"
IFS=$'\t' read -r bcd_device bcd_mount < <(
    python3 - "$bcd_plist" <<'PY'
import plistlib
from pathlib import Path
import sys

entities = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devices = [item.get("dev-entry") for item in entities
           if item.get("content-hint") == "GUID_partition_scheme"]
mounts = [item.get("mount-point") for item in entities if item.get("mount-point")]
if len(devices) != 1 or len(mounts) != 1:
    raise SystemExit(f"expected one GPT device and one mounted volume, got {devices!r} {mounts!r}")
print(f"{devices[0]}\t{mounts[0]}")
PY
)
[[ -n $bcd_device && -n $bcd_mount ]] || {
    print -u2 'failed to mount the proven WinPE RAM disk'; exit 2
}
recovery_bcd=$output/runtime/boot-bcd
cp -c "$bcd_mount/efi/microsoft/boot/bcd" "$recovery_bcd"
hdiutil detach "$bcd_device" >/dev/null
bcd_device=
[[ $(shasum -a 256 "$recovery_bcd" | awk '{print $1}') == \
    dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7 ]] || {
    print -u2 'recovery WinPE BCD is not the hardware-proven v11 BCD'; exit 3
}

cp -c "$base_wim" "$boot_wim"
cp -c "$action" "$output/runtime/aic-hal-recovery.cmd"
# WinPE's shell parser expects the same CRLF-formatted INI used by the
# Microsoft image.  Keep the source reviewable as LF, but normalize the
# packaged runtime copy before injecting it into the WIM.
perl -pe 's/\r?\n/\r\n/g' "$shell" > "$output/runtime/winpeshl.ini"
wimlib-imagex extract "$windows_install_wim" 1 Windows/System32/certutil.exe \
    --preserve-dir-structure --dest-dir="$output/tool-extract" >/dev/null
cp -c "$output/tool-extract/Windows/System32/certutil.exe" "$output/runtime/certutil.exe"
cp -c "$recovery_hal" "$output/recovery/HalExtAppleInterruptController.dll"
cp -c "$readgate" "$output/readgate/aurora-readgate.exe"
cp -c "$hold" "$output/recovery/HOLD"
cp -c "$recovery_certs"/*.cer "$output/certs"

wim_commands=$output/wim-update.txt
{
    print -r -- "add '$output/runtime/aic-hal-recovery.cmd' '\\Windows\\System32\\aic-hal-recovery.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$output/runtime/certutil.exe' '\\Windows\\System32\\certutil.exe'"
    print -r -- "add '$output/recovery' '\\recovery'"
    print -r -- "add '$output/readgate' '\\readgate'"
    print -r -- "add '$output/certs' '\\certs'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/aic-hal-recovery.cmd Windows/System32/winpeshl.ini \
    Windows/System32/certutil.exe \
    recovery/HalExtAppleInterruptController.dll recovery/HOLD \
    readgate/aurora-readgate.exe \
    certs/OEM_Root_CA_2017.cer certs/OEM_Intermediate_Cert_2017.cer \
    certs/OEM_Test_Cert_2017.cer \
    --preserve-dir-structure --dest-dir="$verify" >/dev/null
cmp -s "$verify/Windows/System32/aic-hal-recovery.cmd" "$action"
cmp -s "$verify/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
cmp -s "$verify/Windows/System32/certutil.exe" "$output/runtime/certutil.exe"
cmp -s "$verify/recovery/HalExtAppleInterruptController.dll" "$recovery_hal"
cmp -s "$verify/readgate/aurora-readgate.exe" "$readgate"
cmp -s "$verify/recovery/HOLD" "$hold"
cmp -s "$verify/certs/OEM_Root_CA_2017.cer" "$recovery_certs/OEM_Root_CA_2017.cer"
cmp -s "$verify/certs/OEM_Intermediate_Cert_2017.cer" "$recovery_certs/OEM_Intermediate_Cert_2017.cer"
cmp -s "$verify/certs/OEM_Test_Cert_2017.cer" "$recovery_certs/OEM_Test_Cert_2017.cer"
wimlib-imagex dir "$boot_wim" 2 --path=Windows/System32/aic-hal-recovery.cmd >/dev/null
wimlib-imagex dir "$boot_wim" 2 --path=Windows/System32/winpeshl.ini >/dev/null
wimlib-imagex dir "$boot_wim" 2 --path=Windows/System32/certutil.exe >/dev/null
wimlib-imagex dir "$boot_wim" 2 --path=recovery/HalExtAppleInterruptController.dll >/dev/null
wimlib-imagex dir "$boot_wim" 2 --path=readgate/aurora-readgate.exe >/dev/null

WINDOWS_SETUP_TREE="$setup_tree" WINPE_BOOT_BCD="$recovery_bcd" \
    "$script_dir/build-winpe-fat-ramdisk.sh" \
    "$boot_wim" "$ramdisk" >/dev/null
print "J414s HAL recovery WinPE ready: $ramdisk"
shasum -a 256 "$ramdisk" "$boot_wim"
