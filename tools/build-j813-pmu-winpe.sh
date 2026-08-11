#!/bin/zsh
set -euo pipefail

project_dir=${0:a:h:h}
source_image=${1:-$project_dir/build/m5-air/windows-setup/j813-winpe-arm64.img}
output_image=${2:-$project_dir/build/m5-air/windows-setup/j813-winpe-arm64-pmu-checksum.img}
patcher=$project_dir/tools/patch-windows-arm64-pmu.py

for command_name in hdiutil wimlib-imagex python3 shasum; do
    command -v "$command_name" >/dev/null || {
        print -u2 "missing required command: $command_name"
        exit 2
    }
done

[[ -f $source_image ]] || {
    print -u2 "source WinPE image not found: $source_image"
    exit 2
}
[[ -f $patcher ]] || {
    print -u2 "PMU patcher not found: $patcher"
    exit 2
}
[[ ${source_image:a} != ${output_image:a} ]] || {
    print -u2 "refusing to modify the source image in place"
    exit 2
}

work_dir=$(mktemp -d "${TMPDIR:-/tmp}/aurora-j813-pmu-winpe.XXXXXX")
mount_point=$work_dir/mnt
attach_log=$work_dir/hdiutil-attach.log
device=

cleanup() {
    local exit_code=$?
    if [[ -n $device ]]; then
        sync
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
    rm -rf "$work_dir"
    exit $exit_code
}
trap cleanup EXIT INT TERM

mkdir -p \
    "$mount_point" \
    "$work_dir/extract/boot" \
    "$work_dir/extract/system32" \
    "$work_dir/patched" \
    "$work_dir/verify/boot" \
    "$work_dir/verify/system32"
rm -f "$output_image"
cp -c "$source_image" "$output_image" 2>/dev/null || cp "$source_image" "$output_image"

hdiutil attach -readwrite -owners off -nobrowse -mountpoint "$mount_point" \
    "$output_image" >"$attach_log"
device=$(awk '/^\/dev\/disk[0-9]+[[:space:]]/ {print $1; exit}' "$attach_log")
[[ -n $device ]] || {
    print -u2 "unable to identify attached disk device"
    exit 3
}

boot_wim=$work_dir/boot.wim
cp "$mount_point/sources/boot.wim" "$boot_wim"

wimlib-imagex extract "$boot_wim" 2 Windows/System32/Boot/winload.efi \
    --dest-dir="$work_dir/extract/boot" >/dev/null
wimlib-imagex extract "$boot_wim" 2 Windows/System32/winload.efi \
    --dest-dir="$work_dir/extract/system32" >/dev/null

boot_winload=$work_dir/extract/boot/winload.efi
system_winload=$work_dir/extract/system32/winload.efi
patched_boot=$work_dir/patched/boot-winload.efi
patched_system=$work_dir/patched/system32-winload.efi

python3 "$patcher" --require-patches "$boot_winload" "$patched_boot"
python3 "$patcher" --require-patches "$system_winload" "$patched_system"

wim_update_file=$work_dir/wim-update.txt
{
    print -r -- "add \"$patched_boot\" /Windows/System32/Boot/winload.efi"
    print -r -- "add \"$patched_system\" /Windows/System32/winload.efi"
} >"$wim_update_file"

wimlib-imagex update "$boot_wim" 2 --check <"$wim_update_file" >/dev/null
wimlib-imagex verify "$boot_wim" >/dev/null
wimlib-imagex extract "$boot_wim" 2 Windows/System32/Boot/winload.efi \
    --dest-dir="$work_dir/verify/boot" >/dev/null
wimlib-imagex extract "$boot_wim" 2 Windows/System32/winload.efi \
    --dest-dir="$work_dir/verify/system32" >/dev/null

cmp "$patched_boot" "$work_dir/verify/boot/winload.efi"
cmp "$patched_system" "$work_dir/verify/system32/winload.efi"

cp "$boot_wim" "$mount_point/sources/boot.wim"
sync
hdiutil detach "$device" >/dev/null
device=

image_sha=$(shasum -a 256 "$output_image" | awk '{print $1}')
print "WinPE PMU image ready"
print "source=$source_image"
print "output=$output_image"
print "sha256=$image_sha"
