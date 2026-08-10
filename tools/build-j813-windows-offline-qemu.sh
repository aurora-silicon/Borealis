#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
windows_iso=${WINDOWS_ISO:-${project_dir:h}/OS Images/windows/Win11_25H2_English_Arm64_v2.iso}
output_dir=${1:-$project_dir/build/m5-air/windows-offline}
output_dir=${output_dir:A}
raw_disk=$output_dir/j813-windows-pro-arm64.raw
manifest=$output_dir/j813-windows-copy-plan.json
result_img=$output_dir/j813-windows-result.img
result_dmg=$output_dir/j813-windows-result.dmg
result_tag=$output_dir/AURORA-J813-RESULT.TAG
setup_tag=$output_dir/AURORA-J813-SETUP.TAG
action=$project_dir/integration/qemu/nvme/deploy-j813-windows-offline.cmd
manifest_tool=$script_dir/j813-windows-disk-manifest.py
qemu=${QEMU:-/opt/homebrew/bin/qemu-system-aarch64}
firmware=${UEFI_CODE:-/opt/homebrew/share/qemu/edk2-aarch64-code.fd}
timeout_seconds=${QEMU_TIMEOUT_SECONDS:-3600}

# This is exactly the 1 MiB-aligned subspan of the already measured free gap:
# target 4 KiB LBAs 61,460,992 .. 120,827,391 inclusive.
disk_blocks=59366400
disk_bytes=$((disk_blocks * 4096))

for input in "$windows_iso" "$action" "$manifest_tool" "$qemu" "$firmware"; do
    [[ -f $input && -r $input ]] || { print -u2 "missing input: $input"; exit 2; }
done
for command_name in wimlib-imagex xorriso hdiutil diskutil dd python3 shasum; do
    command -v $command_name >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done
[[ $timeout_seconds == <1-> ]] || { print -u2 'QEMU_TIMEOUT_SECONDS must be positive'; exit 2; }
[[ ! -e $raw_disk && ! -e $manifest ]] || {
    print -u2 "refusing to overwrite an existing J813 Windows image or manifest in $output_dir"
    exit 3
}

work=$(mktemp -d "${TMPDIR:-/tmp}/aurora-j813-windows.XXXXXX")
result_device=
qemu_pid=
cleanup() {
    if [[ -n $qemu_pid ]] && kill -0 $qemu_pid >/dev/null 2>&1; then
        kill -TERM $qemu_pid >/dev/null 2>&1 || true
        wait $qemu_pid >/dev/null 2>&1 || true
    fi
    if [[ -n $result_device ]]; then
        hdiutil detach $result_device >/dev/null 2>&1 || true
    fi
    chmod -R u+w "$work" >/dev/null 2>&1 || true
    rm -rf -- "$work"
}
trap cleanup EXIT HUP INT TERM

mkdir -p "$output_dir" "$work/iso/sources" "$work/result-root"
print 'aurora.j813.windows.setup.v1' >$setup_tag
print 'aurora.j813.windows.result.v1' >$result_tag
cp -f $result_tag "$work/result-root/AURORA-J813-RESULT.TAG"

# Modify only Setup's WinPE index.  The official install.wim stays byte-for-byte
# unchanged in the reconstructed ISO.
cp -c /Volumes/CCCOMA_A64FRE_EN-US_DV9/sources/boot.wim "$work/boot.wim"
python3 - "$action" "$work/action.cmd" <<'PY'
from pathlib import Path
import sys
text = Path(sys.argv[1]).read_text(encoding="utf-8").replace("\r\n", "\n")
Path(sys.argv[2]).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY
print '[LaunchApps]' >"$work/winpeshl.ini"
print '%SYSTEMROOT%\System32\cmd.exe, /c %SYSTEMROOT%\System32\ntasi-j813-deploy.cmd' \
    >>"$work/winpeshl.ini"
{
    print -r -- "add '$work/action.cmd' '\\Windows\\System32\\ntasi-j813-deploy.cmd'"
    print -r -- "add '$work/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
} | wimlib-imagex update "$work/boot.wim" 2 --check >/dev/null

ditto /Volumes/CCCOMA_A64FRE_EN-US_DV9 "$work/iso"
cp -f "$work/boot.wim" "$work/iso/sources/boot.wim"
cp -f $setup_tag "$work/iso/AURORA-J813-SETUP.TAG"
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -J -joliet-long -R \
    -volid AURORA_J813_SETUP -eltorito-alt-boot \
    -e efi/microsoft/boot/efisys_noprompt.bin -no-emul-boot \
    -o "$work/j813-setup.iso" "$work/iso" >/dev/null 2>&1

hdiutil create -quiet -srcfolder "$work/result-root" -sectors 131072 \
    -fs 'MS-DOS FAT32' -volname AURORA_RESULT -layout NONE "$result_dmg"
attach_output=$(hdiutil attach -readonly -nomount "$result_dmg")
result_device=$(print -r -- "$attach_output" | awk '/^\/dev\/disk/ {print $1; exit}')
dd if="/dev/r${result_device#/dev/}" of="$result_img" bs=1048576 status=none
hdiutil detach $result_device >/dev/null
result_device=
rm -f "$result_dmg"

mkfile -n $disk_bytes "$raw_disk"
set +e
"$qemu" -machine virt,gic-version=3,its=off -accel hvf -cpu host -smp 6 -m 8G \
    -bios "$firmware" -device ramfb -device qemu-xhci,id=xhci \
    -drive "if=none,id=system,format=raw,file=$raw_disk,cache=unsafe" \
    -device nvme,drive=system,serial=AURORAJ813STAGE,logical_block_size=4096,physical_block_size=4096 \
    -drive "if=none,id=result,format=raw,file=$result_img,cache=unsafe" \
    -device usb-storage,drive=result,removable=on \
    -drive "if=none,id=setup,format=raw,file=$work/j813-setup.iso,readonly=on" \
    -device usb-storage,drive=setup,removable=on,bootindex=1 \
    -nic none -serial "file:$output_dir/j813-windows-qemu-serial.log" \
    -display none -no-reboot &
qemu_pid=$!
deadline=$((SECONDS + timeout_seconds))
timed_out=0
while kill -0 $qemu_pid >/dev/null 2>&1; do
    if (( SECONDS >= deadline )); then
        timed_out=1
        kill -TERM $qemu_pid >/dev/null 2>&1 || true
        break
    fi
    sleep 2
done
wait $qemu_pid
qemu_status=$?
qemu_pid=
set -e
(( ! timed_out && qemu_status == 0 )) || {
    print -u2 "J813 Windows deployment VM failed (timeout=$timed_out status=$qemu_status)"
    exit 4
}

attach_output=$(hdiutil attach -readonly "$result_img")
result_device=$(print -r -- "$attach_output" | awk 'NR == 1 {print $1}')
mount_point=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 {mount=$NF} END {print mount}')
[[ -f $mount_point/j813-windows-deploy.result ]] || {
    print -u2 'deployment result marker missing'; exit 5
}
[[ $(tr -d '\r\n[:space:]' <$mount_point/j813-windows-deploy.result) == 0 ]] || {
    tail -160 $mount_point/j813-windows-deploy.log >&2; exit 5
}
cp -f $mount_point/j813-windows-deploy.log "$output_dir/"
hdiutil detach $result_device >/dev/null
result_device=

python3 "$manifest_tool" "$raw_disk" --output "$manifest"
shasum -a 256 "$raw_disk" "$manifest" >"$output_dir/SHA256SUMS.txt"
print "READY: offline Windows disk image"
print "image=$raw_disk"
print "manifest=$manifest"
print "note=read-only copy plan only; no physical target was modified"
