#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a RAM-only WinPE image that disables experimental AppleBcmWifi TCM
# routes in the offline internal Windows SYSTEM hive without touching the HAL.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_dir=${BASE_WINPE_DIR:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17}
base_wim=${BASE_WINPE_WIM:-$base_dir/boot.wim}
base_ramdisk=${BASE_WINPE_RAMDISK:-$base_dir/j414s-aic-hal-recovery-winpe-v17.img}
setup_tree=${WINDOWS_SETUP_TREE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon/build/vm/hvf-aic3-driver/iso-tree}
output=${1:-$project_dir/build/j414s-apple-bcm-wifi-route-recovery-winpe-v1}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
action=$project_dir/integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-route-recovery.cmd
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-route-recovery-winpeshl.ini
base_wim_sha256=b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792
base_ramdisk_sha256=9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e
bcd_sha256=dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7

for input in "$base_wim" "$base_ramdisk" "$action" "$shell" \
    "$script_dir/build-winpe-fat-ramdisk.sh"; do
    [[ -f $input ]] || { print -u2 "missing Wi-Fi recovery input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite Wi-Fi recovery output: $output"; exit 2; }
for command_name in wimlib-imagex shasum python3 hdiutil cmp; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
[[ $(shasum -a 256 "$base_wim" | awk '{print $1}') == $base_wim_sha256 ]] || {
    print -u2 'base recovery WIM is not the hardware-proven v17 image'; exit 3
}
[[ $(shasum -a 256 "$base_ramdisk" | awk '{print $1}') == $base_ramdisk_sha256 ]] || {
    print -u2 'base recovery RAM disk is not the hardware-proven v17 image'; exit 3
}

mkdir -p "$output/runtime"
cp -c "$base_wim" "$boot_wim"
perl -pe 's/\r?\n/\r\n/g' "$action" > "$output/runtime/apple-bcm-wifi-route-recovery.cmd"
perl -pe 's/\r?\n/\r\n/g' "$shell" > "$output/runtime/winpeshl.ini"
wim_commands=$output/wim-update.txt
{
    print -r -- "delete '\\Windows\\System32\\aic-hal-recovery.cmd'"
    print -r -- "delete '\\recovery\\HalExtAppleInterruptController.dll'"
    print -r -- "add '$output/runtime/apple-bcm-wifi-route-recovery.cmd' '\\Windows\\System32\\apple-bcm-wifi-route-recovery.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/apple-bcm-wifi-route-recovery.cmd \
    Windows/System32/winpeshl.ini package/AppleNvme.inf \
    readgate/aurora-readgate.exe certs/OEM_Root_CA_2017.cer \
    certs/OEM_Intermediate_Cert_2017.cer certs/OEM_Test_Cert_2017.cer \
    --preserve-dir-structure --dest-dir="$verify" >/dev/null
cmp -s "$verify/Windows/System32/apple-bcm-wifi-route-recovery.cmd" \
    "$output/runtime/apple-bcm-wifi-route-recovery.cmd"
cmp -s "$verify/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
if wimlib-imagex dir "$boot_wim" 2 --path=Windows/System32/aic-hal-recovery.cmd >/dev/null 2>&1; then
    print -u2 'obsolete HAL recovery action survived in the Wi-Fi-only WIM'; exit 3
fi
if wimlib-imagex dir "$boot_wim" 2 --path=recovery/HalExtAppleInterruptController.dll >/dev/null 2>&1; then
    print -u2 'HAL payload survived in the Wi-Fi-only WIM'; exit 3
fi

attached_device=
cleanup() {
    [[ -z $attached_device ]] || hdiutil detach "$attached_device" >/dev/null 2>&1 || true
}
trap cleanup EXIT
attach_plist=$output/base-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$base_ramdisk" > "$attach_plist"
IFS=$'\t' read -r attached_device base_mount < <(
    python3 - "$attach_plist" <<'PY'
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
recovery_bcd=$output/runtime/boot-bcd
cp -c "$base_mount/efi/microsoft/boot/bcd" "$recovery_bcd"
hdiutil detach "$attached_device" >/dev/null
attached_device=
[[ $(shasum -a 256 "$recovery_bcd" | awk '{print $1}') == $bcd_sha256 ]] || {
    print -u2 'recovery BCD is not the hardware-proven v11/v17 BCD'; exit 3
}

WINDOWS_SETUP_TREE="$setup_tree" WINPE_BOOT_BCD="$recovery_bcd" \
    "$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk" >/dev/null

completed_plist=$output/completed-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$ramdisk" > "$completed_plist"
IFS=$'\t' read -r attached_device completed_mount < <(
    python3 - "$completed_plist" <<'PY'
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
cmp -s "$completed_mount/sources/boot.wim" "$boot_wim"
cmp -s "$completed_mount/efi/microsoft/boot/bcd" "$recovery_bcd"
hdiutil detach "$attached_device" >/dev/null
attached_device=

print "J414s AppleBcmWifi route recovery WinPE ready: $ramdisk"
shasum -a 256 "$ramdisk" "$boot_wim"
