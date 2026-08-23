#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
# Build a raw FAT WinPE image accepted by Mu's appended-RAMdisk helper.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}
setup_tree=${WINDOWS_SETUP_TREE:-$asahi_root/build/vm/hvf-aic3-driver/iso-tree}
boot_bcd=${WINPE_BOOT_BCD:-$setup_tree/efi/microsoft/boot/bcd}
slack_mib=${WINPE_FAT_SLACK_MIB:-128}
boot_wim=${1:?usage: build-winpe-fat-ramdisk.sh BOOT.WIM OUTPUT.IMG}
output=${2:?usage: build-winpe-fat-ramdisk.sh BOOT.WIM OUTPUT.IMG}
header_tool=$script_dir/prepare-appended-fat-ramdisk.py

for required in \
    "$boot_wim" \
    "$setup_tree/efi/boot/bootaa64.efi" \
    "$boot_bcd" \
    "$setup_tree/boot/boot.sdi" \
    "$header_tool"; do
    [[ -f $required ]] || { print -u2 "missing WinPE FAT input: $required"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite WinPE image: $output"; exit 2; }
for command_name in hdiutil ditto shasum python3 dd; do
    command -v $command_name >/dev/null || {
        print -u2 "$command_name is required"; exit 2
    }
done
[[ $slack_mib == <-> && $slack_mib -ge 16 && $slack_mib -le 256 ]] || {
    print -u2 'WINPE_FAT_SLACK_MIB must be an integer from 16 through 256'
    exit 2
}

work=$(mktemp -d "${TMPDIR:-/tmp}/aurora-winpe-fat.XXXXXX")
attached_device=
cleanup() {
    if [[ -n $attached_device ]]; then
        hdiutil detach "$attached_device" >/dev/null 2>&1 || true
    fi
    chflags -R nouchg,noschg "$work" >/dev/null 2>&1 || true
    chmod -R u+w "$work" >/dev/null 2>&1 || true
    rm -rf -- "$work"
}
trap cleanup EXIT

mkdir -p "$work/root/sources" "${output:h}"
COPYFILE_DISABLE=1 ditto "$setup_tree/efi" "$work/root/efi"
COPYFILE_DISABLE=1 ditto "$setup_tree/boot" "$work/root/boot"
cp -c "$boot_wim" "$work/root/sources/boot.wim"
# ditto preserves the setup tree's read-only modes, so the bootmgfw.efi publish
# below fails with "Permission denied" on a directory it has to write into.
chmod -R u+w "$work/root"
COPYFILE_DISABLE=1 cp "$boot_bcd" "$work/root/efi/microsoft/boot/bcd"
cmp -s "$boot_bcd" "$work/root/efi/microsoft/boot/bcd" || {
    print -u2 "WinPE BCD copy verification failed"
    exit 2
}

# Mu's BootRamdiskHelperDxe builds its load option against the hardcoded path
# \EFI\Microsoft\Boot\bootmgfw.efi. WinPE media ships the boot manager only
# under the removable-media name efi/boot/bootaa64.efi, so BDS expanded the
# option to <null string> and silently fell through to the internal ESP.
# Publish the same binary under the path Mu asks for.
if [[ ! -e "$work/root/efi/microsoft/boot/bootmgfw.efi" ]]; then
    [[ -e "$work/root/efi/boot/bootaa64.efi" ]] || {
        print -u2 "WinPE tree has neither efi/microsoft/boot/bootmgfw.efi nor efi/boot/bootaa64.efi"
        exit 2
    }
    mkdir -p "$work/root/efi/microsoft/boot"
    COPYFILE_DISABLE=1 cp "$work/root/efi/boot/bootaa64.efi" \
        "$work/root/efi/microsoft/boot/bootmgfw.efi"
fi

content_bytes=$(python3 - "$work/root" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
print(sum(path.stat().st_size for path in root.rglob("*") if path.is_file()))
PY
)
image_bytes=$((content_bytes + slack_mib * 1024 * 1024))
image_bytes=$((((image_bytes + 0xFFFFFF) / 0x1000000) * 0x1000000))
((image_bytes <= 0x40000000)) || {
    print -u2 "WinPE FAT image exceeds Mu's 1 GiB contract: $image_bytes bytes"
    exit 2
}

image_base=$work/aurora-winpe
COPYFILE_DISABLE=1 hdiutil create -quiet -srcfolder "$work/root" \
    -sectors "$((image_bytes / 512))" -fs 'MS-DOS FAT32' \
    -volname AURORA_WINPE -layout NONE "$image_base"
generated=$image_base.dmg
attach_plist=$work/attach.plist
hdiutil attach -readonly -nomount -plist "$generated" > "$attach_plist"
attached_device=$(python3 - "$attach_plist" <<'PY'
import pathlib, plistlib, sys
record = plistlib.loads(pathlib.Path(sys.argv[1]).read_bytes())
devices = [
    entry.get("dev-entry")
    for entry in record.get("system-entities", [])
    if entry.get("dev-entry")
]
if len(devices) != 1:
    raise SystemExit(f"expected one layout-NONE device, got {devices!r}")
print(devices[0])
PY
)
flat_image=$work/aurora-winpe-flat.img
dd if="/dev/r${attached_device#/dev/}" of="$flat_image" bs=1048576 status=none
hdiutil detach "$attached_device" >/dev/null
attached_device=

# hdiutil's -layout NONE produces a bare FAT volume with no partition table.
# BootRamdiskHelperDxe registers that fine and then hard-requires the exact
# VirtualDisk/HD(1,GPT) data child with UniquePartitionGUID
# 4E544153-492D-4742-9414-000000000002, which EDK2's PartitionDxe can only
# publish for a GPT disk -- so a flat image dead-ends in ConnectController and
# the firmware silently boots the internal ESP instead. Wrap it here so every
# image is born bootable rather than patched afterwards.
rm -f "$output"
python3 "${0:h}/wrap-fat-ramdisk-gpt.py" --input "$flat_image" --output "$output" >/dev/null

header=$work/header.bin
python3 "$header_tool" --input "$output" --header-output "$header" >/dev/null
print "WinPE FAT ramdisk ready: $output"
shasum -a 256 "$output" "$boot_wim"
