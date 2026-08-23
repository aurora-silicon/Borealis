#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
# Service the official Arm64 ADK WinPE WIM with PowerShell/WMI in a disposable
# QEMU guest. This is host-only and never talks to the physical target.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
adk=${1:?usage: service-arm64-winpe-powershell-qemu.sh ADK_ARM64_DIR OUTPUT_WIM}
output=${2:?usage: service-arm64-winpe-powershell-qemu.sh ADK_ARM64_DIR OUTPUT_WIM}
adk=${adk:A}
output=${output:A}
asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}
qemu=${QEMU:-$asahi_root/build/qemu-aic2/qemu-system-aarch64}
firmware=${UEFI_CODE:-$asahi_root/build/vm/hvf-native-gic-smoke/firmware/edk2-aarch64-code.fd}
setup_tree=${WINDOWS_SETUP_TREE:-$asahi_root/build/vm/hvf-aic3-driver/iso-tree}
action=$project_dir/integration/qemu/nvme/service-winpe-powershell.cmd
timeout_seconds=${QEMU_TIMEOUT_SECONDS:-900}

packages=(WMI NetFX Scripting PowerShell StorageWMI)
required=(
    "$qemu" "$firmware" "$setup_tree/sources/boot.wim"
    "$setup_tree/efi/microsoft/boot/efisys_noprompt.bin"
    "$action" "$adk/winpe.wim"
)
for package in $packages; do
    required+=("$adk/WinPE_OCs/WinPE-$package.cab")
    required+=("$adk/WinPE_OCs/en-us/WinPE-${package}_en-us.cab")
done
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing WinPE service input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite WinPE output: $output"; exit 2; }
for command_name in wimlib-imagex xorriso hdiutil diskutil dd mkfile shasum; do
    command -v $command_name >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done
[[ $timeout_seconds == <1-> ]] || { print -u2 'QEMU_TIMEOUT_SECONDS must be positive'; exit 2; }
wimlib-imagex info "$adk/winpe.wim" 1 | grep -Fq 'Architecture:           ARM64' || {
    print -u2 'refusing to service a non-Arm64 WIM'; exit 3
}

work=$(mktemp -d "${TMPDIR:-/tmp}/aurora-winpe-service.XXXXXX")
output_device=
qemu_pid=
cleanup() {
    if [[ -n $qemu_pid ]] && kill -0 "$qemu_pid" >/dev/null 2>&1; then
        kill -TERM "$qemu_pid" >/dev/null 2>&1 || true
        wait "$qemu_pid" >/dev/null 2>&1 || true
    fi
    if [[ -n $output_device ]]; then
        hdiutil detach "$output_device" >/dev/null 2>&1 || true
    fi
    chmod -R u+w "$work" >/dev/null 2>&1 || true
    rm -rf -- "$work"
}
trap cleanup EXIT HUP INT TERM

mkdir -p "$work/setup" "$work/input/WinPE_OCs/en-us" "$work/result-root"
rsync -a --exclude 'sources/install.wim' "$setup_tree/" "$work/setup/"
python3 - "$action" "$work/action.cmd" <<'PY'
from pathlib import Path
import sys
text = Path(sys.argv[1]).read_text(encoding="utf-8").replace("\r\n", "\n")
Path(sys.argv[2]).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY
print '[LaunchApps]' >"$work/winpeshl.ini"
print '%SYSTEMROOT%\System32\cmd.exe, /c %SYSTEMROOT%\System32\ntasi-service-winpe.cmd' \
    >>"$work/winpeshl.ini"
{
    print -r -- "add '$work/action.cmd' '\\Windows\\System32\\ntasi-service-winpe.cmd'"
    print -r -- "add '$work/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
} | wimlib-imagex update "$work/setup/sources/boot.wim" 2 --check >/dev/null
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -J -joliet-long -R \
    -volid AURORA_WINPE_SERVICE -eltorito-alt-boot \
    -e efi/microsoft/boot/efisys_noprompt.bin -no-emul-boot \
    -o "$work/service-boot.iso" "$work/setup" >/dev/null 2>&1

cp -c "$adk/winpe.wim" "$work/input/winpe.wim"
cp -c "$adk/WinPE_OCs"/*.cab "$work/input/WinPE_OCs/"
cp -c "$adk/WinPE_OCs/en-us"/*.cab "$work/input/WinPE_OCs/en-us/"
print 'aurora.winpe.service.input.v1' >"$work/input/AURORA-WINPE-SERVICE.TAG"
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -J -joliet-long -R \
    -volid AURORA_WINPE_INPUT -o "$work/service-input.iso" "$work/input" >/dev/null 2>&1

print 'aurora.winpe.service.result.v1' >"$work/result-root/AURORA-WINPE-RESULT.TAG"
hdiutil create -quiet -srcfolder "$work/result-root" -sectors 4194304 \
    -fs 'MS-DOS FAT32' -volname AURORA_RESULT -layout NONE "$work/result-fat"
hdiutil attach -readonly -nomount "$work/result-fat.dmg" | \
    awk '/^\/dev\/disk/ {print $1; exit}' >"$work/result-device.txt"
result_device=$(<"$work/result-device.txt")
dd if="/dev/r${result_device#/dev/}" of="$work/result.img" bs=1048576 status=none
hdiutil detach "$result_device" >/dev/null
mkfile -n 12g "$work/scratch.img"

set +e
"$qemu" -machine virt,gic-version=3,its=off -accel hvf -cpu host -smp 4 -m 6G \
    -bios "$firmware" -device ramfb -device qemu-xhci,id=xhci \
    -drive "if=none,id=scratch,format=raw,file=$work/scratch.img,cache=unsafe" \
    -device nvme,drive=scratch,serial=AURORASCRATCH \
    -drive "if=none,id=result,format=raw,file=$work/result.img,cache=unsafe" \
    -device usb-storage,drive=result,removable=on \
    -drive "if=none,id=input,format=raw,file=$work/service-input.iso,readonly=on" \
    -device usb-storage,drive=input,removable=on \
    -drive "if=none,id=setup,format=raw,file=$work/service-boot.iso,readonly=on" \
    -device usb-storage,drive=setup,removable=on,bootindex=1 \
    -nic none -serial "file:$work/serial.log" -display none -no-reboot &
qemu_pid=$!
deadline=$((SECONDS + timeout_seconds))
timed_out=0
while kill -0 "$qemu_pid" >/dev/null 2>&1; do
    if (( SECONDS >= deadline )); then
        timed_out=1
        kill -TERM "$qemu_pid" >/dev/null 2>&1 || true
        break
    fi
    sleep 2
done
wait "$qemu_pid"
qemu_status=$?
qemu_pid=
set -e
cp -f "$work/serial.log" "${output:h}/service-winpe-qemu-serial.log" 2>/dev/null || true
(( ! timed_out && qemu_status == 0 )) || {
    print -u2 "WinPE service VM failed (timeout=$timed_out status=$qemu_status)"; exit 3
}

attach_output=$(hdiutil attach -readonly "$work/result.img")
output_device=$(print -r -- "$attach_output" | awk 'NR == 1 {print $1}')
mount_point=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 {mount=$NF} END {print mount}')
[[ -f "$mount_point/service-winpe.result" ]] || { print -u2 'service result marker missing'; exit 3; }
[[ $(tr -d '\r\n[:space:]' <"$mount_point/service-winpe.result") == 0 ]] || {
    tail -120 "$mount_point/service-winpe.log" >&2; exit 3
}
[[ -f "$mount_point/serviced-winpe.wim" ]] || { print -u2 'serviced WIM missing'; exit 3; }
cp -c "$mount_point/serviced-winpe.wim" "$output"
hdiutil detach "$output_device" >/dev/null
output_device=
wimlib-imagex verify "$output"
wimlib-imagex dir "$output" 1 --path=Windows/System32/WindowsPowerShell/v1.0/powershell.exe >/dev/null
print "Serviced Arm64 WinPE: $output"
shasum -a 256 "$output"
