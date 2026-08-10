#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a guarded RAM-only WinPE image that deploys one signed AppleBcmWifi
# package into the read-gated offline internal Windows installation.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_dir=${BASE_WINPE_DIR:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17}
base_wim=${BASE_WINPE_WIM:-$base_dir/boot.wim}
base_ramdisk=${BASE_WINPE_RAMDISK:-$base_dir/j414s-aic-hal-recovery-winpe-v17.img}
setup_tree=${WINDOWS_SETUP_TREE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon/build/vm/hvf-aic3-driver/iso-tree}
candidate=${APPLE_BCM_WIFI_CANDIDATE_PACKAGE:-$project_dir/build/apple-bcm-wireless-pair-stage/package-wifi}
output=${1:-$project_dir/build/j414s-apple-bcm-wifi-candidate-winpe}
output=${output:A}
action=$project_dir/integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-candidate-install.cmd
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/apple-bcm-wifi-candidate-winpeshl.ini
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
base_wim_sha256=b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792
base_ramdisk_sha256=9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e
bcd_sha256=dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7

for input in "$base_wim" "$base_ramdisk" "$candidate/AppleBcmWifi.inf" \
    "$candidate/AppleBcmWifi.sys" "$candidate/AppleBcmWifi.cat" \
    "$action" "$shell" "$script_dir/build-winpe-fat-ramdisk.sh"; do
    [[ -f $input ]] || { print -u2 "missing Wi-Fi candidate input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite Wi-Fi candidate output: $output"; exit 2; }
for command_name in wimlib-imagex shasum python3 hdiutil cmp; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
[[ $(shasum -a 256 "$base_wim" | awk '{print $1}') == $base_wim_sha256 ]] || {
    print -u2 'base WIM is not the hardware-proven v17 image'; exit 3
}
[[ $(shasum -a 256 "$base_ramdisk" | awk '{print $1}') == $base_ramdisk_sha256 ]] || {
    print -u2 'base RAM disk is not the hardware-proven v17 image'; exit 3
}
if find "$candidate" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing to embed private key material'; exit 3
fi

sys_sha=$(shasum -a 256 "$candidate/AppleBcmWifi.sys" | awk '{print $1}')
inf_sha=$(shasum -a 256 "$candidate/AppleBcmWifi.inf" | awk '{print $1}')
cat_sha=$(shasum -a 256 "$candidate/AppleBcmWifi.cat" | awk '{print $1}')
# The installer identifies the candidate OEM INF inside the offline image by
# the exact "DriverVer = <date>,<version>" line, so the date MUST come from
# the packaged INF itself.  A hardcoded date here once lagged the INF's date
# by one day and made every deployment abort at superseded-package removal
# with the old driver still bound (runs 0.64-v1 and 0.65-v1).
driver_ver=$(awk -F= '/^DriverVer[[:space:]]*=/{gsub(/[[:space:]]/, "", $2); print $2; exit}' "$candidate/AppleBcmWifi.inf")
[[ $driver_ver == */*/*,* ]] || { print -u2 'candidate INF has no parseable DriverVer date,version'; exit 3; }
version=${driver_ver#*,}
[[ -n $version ]] || { print -u2 'candidate INF has no DriverVer version'; exit 3; }
grep -Fq "DriverVer = $driver_ver" "$candidate/AppleBcmWifi.inf" || {
    print -u2 "candidate INF does not contain the literal 'DriverVer = $driver_ver' the installer matches"; exit 3
}
build_tag=apple-bcm-wifi-$version

mkdir -p "$output/runtime" "$output/candidate-wifi"
cp -c "$base_wim" "$boot_wim"
cp -c "$candidate/AppleBcmWifi.inf" "$candidate/AppleBcmWifi.sys" \
    "$candidate/AppleBcmWifi.cat" "$output/candidate-wifi/"
python3 - "$action" "$output/runtime/apple-bcm-wifi-candidate-install.cmd" \
    "$build_tag" "$sys_sha" "$inf_sha" "$cat_sha" "$driver_ver" <<'PY'
from pathlib import Path
import sys

source, destination = map(Path, sys.argv[1:3])
replacements = {
    "__AURORA_BUILD__": sys.argv[3],
    "__CANDIDATE_SYS_SHA__": sys.argv[4],
    "__CANDIDATE_INF_SHA__": sys.argv[5],
    "__CANDIDATE_CAT_SHA__": sys.argv[6],
    "__CANDIDATE_DRIVER_VER__": sys.argv[7],
}
text = source.read_text(encoding="utf-8").replace("\r\n", "\n")
for old, new in replacements.items():
    assert old in text, f"missing action placeholder {old}"
    text = text.replace(old, new)
assert "__AURORA_" not in text and "__CANDIDATE_" not in text
destination.write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY
perl -pe 's/\r?\n/\r\n/g' "$shell" > "$output/runtime/winpeshl.ini"

wim_commands=$output/wim-update.txt
{
    print -r -- "delete '\\Windows\\System32\\aic-hal-recovery.cmd'"
    print -r -- "delete '\\recovery\\HalExtAppleInterruptController.dll'"
    print -r -- "add '$output/runtime/apple-bcm-wifi-candidate-install.cmd' '\\Windows\\System32\\apple-bcm-wifi-candidate-install.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$output/candidate-wifi' '\\candidate-wifi'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/apple-bcm-wifi-candidate-install.cmd \
    Windows/System32/winpeshl.ini candidate-wifi/AppleBcmWifi.inf \
    candidate-wifi/AppleBcmWifi.sys candidate-wifi/AppleBcmWifi.cat \
    package/AppleNvme.inf package/AppleNvme.sys package/AppleNvme.cat \
    readgate/aurora-readgate.exe certs/OEM_Root_CA_2017.cer \
    certs/OEM_Intermediate_Cert_2017.cer certs/OEM_Test_Cert_2017.cer \
    --preserve-dir-structure --dest-dir="$verify" >/dev/null
cmp -s "$verify/Windows/System32/apple-bcm-wifi-candidate-install.cmd" \
    "$output/runtime/apple-bcm-wifi-candidate-install.cmd"
cmp -s "$verify/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
for member in AppleBcmWifi.inf AppleBcmWifi.sys AppleBcmWifi.cat; do
    cmp -s "$verify/candidate-wifi/$member" "$candidate/$member"
done
[[ $(shasum -a 256 "$verify/candidate-wifi/AppleBcmWifi.sys" | awk '{print $1}') == $sys_sha ]]
[[ $(shasum -a 256 "$verify/candidate-wifi/AppleBcmWifi.inf" | awk '{print $1}') == $inf_sha ]]
[[ $(shasum -a 256 "$verify/candidate-wifi/AppleBcmWifi.cat" | awk '{print $1}') == $cat_sha ]]

attached_device=
cleanup() {
    [[ -z $attached_device ]] || hdiutil detach "$attached_device" >/dev/null 2>&1 || true
}
trap cleanup EXIT
attach_plist=$output/runtime/base-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$base_ramdisk" > "$attach_plist"
IFS=$'\t' read -r attached_device base_mount < <(
    python3 - "$attach_plist" <<'PY'
import plistlib
from pathlib import Path
import sys
entities = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devices = [x.get("dev-entry") for x in entities if x.get("content-hint") == "GUID_partition_scheme"]
mounts = [x.get("mount-point") for x in entities if x.get("mount-point")]
if len(devices) != 1 or len(mounts) != 1:
    raise SystemExit(f"unexpected RAM disk mount: {devices!r} {mounts!r}")
print(f"{devices[0]}\t{mounts[0]}")
PY
)
candidate_bcd=$output/runtime/boot-bcd
cp -c "$base_mount/efi/microsoft/boot/bcd" "$candidate_bcd"
hdiutil detach "$attached_device" >/dev/null
attached_device=
[[ $(shasum -a 256 "$candidate_bcd" | awk '{print $1}') == $bcd_sha256 ]] || {
    print -u2 'candidate BCD is not the hardware-proven recovery BCD'; exit 3
}

WINDOWS_SETUP_TREE="$setup_tree" WINPE_BOOT_BCD="$candidate_bcd" \
    "$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk" >/dev/null

completed_plist=$output/runtime/completed-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$ramdisk" > "$completed_plist"
IFS=$'\t' read -r attached_device completed_mount < <(
    python3 - "$completed_plist" <<'PY'
import plistlib
from pathlib import Path
import sys
entities = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devices = [x.get("dev-entry") for x in entities if x.get("content-hint") == "GUID_partition_scheme"]
mounts = [x.get("mount-point") for x in entities if x.get("mount-point")]
if len(devices) != 1 or len(mounts) != 1:
    raise SystemExit(f"unexpected completed mount: {devices!r} {mounts!r}")
print(f"{devices[0]}\t{mounts[0]}")
PY
)
cmp -s "$completed_mount/sources/boot.wim" "$boot_wim"
cmp -s "$completed_mount/efi/microsoft/boot/bcd" "$candidate_bcd"
hdiutil detach "$attached_device" >/dev/null
attached_device=

print "J414s AppleBcmWifi candidate WinPE ready: $ramdisk"
shasum -a 256 "$ramdisk" "$boot_wim" "$candidate/AppleBcmWifi.sys" \
    "$candidate/AppleBcmWifi.inf" "$candidate/AppleBcmWifi.cat"
