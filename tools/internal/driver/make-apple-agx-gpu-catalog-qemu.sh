#!/bin/zsh
# SPDX-License-Identifier: MIT
# Generate and sign AppleAgxGpu.cat in a throwaway WinPE VM.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
qemu=${QEMU:-$asahi_root/build/qemu-aic2/qemu-system-aarch64}
firmware=${UEFI_CODE:-$asahi_root/build/vm/hvf-native-gic-smoke/firmware/edk2-aarch64-code.fd}
setup_tree=${WINDOWS_SETUP_TREE:-$asahi_root/build/vm/hvf-aic3-driver/iso-tree}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
stage=${STAGE_DIR:-$project_dir/build/apple-agx-gpu-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-agx-gpu-stage.dmg}
startnet=$project_dir/integration/hardware/m2-pro/agx-gpu/catalog-startnet.cmd
winpeshl=$project_dir/integration/hardware/m2-pro/agx-gpu/catalog-winpeshl.ini
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
qemu_lock=${QEMU_CATALOG_LOCK:-/tmp/ntasi-qemu-catalog.lock}
timeout_seconds=${QEMU_TIMEOUT_SECONDS:-240}

for required in "$qemu" "$firmware" "$stage_image" "$startnet" "$winpeshl" \
    "$stage/package/AppleAgxGpu.inf" "$stage/package/AppleAgxGpu.sys" \
    "$stage/package/AppleAgxGpu.cdf" \
    "$wdk/tools/certificates/OEM_Test_Cert_2017.pfx" \
    "$wdk/tools/certificates/OEM_Intermediate_Cert_2017.cer" \
    "$setup_tree/sources/boot.wim" \
    "$setup_tree/efi/microsoft/boot/efisys_noprompt.bin"; do
    [[ -f $required ]] || { print -u2 "missing catalog input: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
command -v lockf >/dev/null || { print -u2 'missing lockf'; exit 2; }
for command_name in wimlib-imagex xorriso hdiutil; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done
[[ $timeout_seconds == <1-> ]] || { print -u2 'QEMU_TIMEOUT_SECONDS must be positive'; exit 2; }

work=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-agx-gpu-catalog.XXXXXX")
device=
qemu_pid=
cleanup() {
    if [[ -n $qemu_pid ]] && kill -0 "$qemu_pid" >/dev/null 2>&1; then
        kill -TERM "$qemu_pid" >/dev/null 2>&1 || true
        wait "$qemu_pid" >/dev/null 2>&1 || true
    fi
    if [[ -n $device ]]; then
        hdiutil detach "$device" -force >/dev/null 2>&1 || true
    fi
    [[ -d $work ]] && rm -rf "$work"
}
trap cleanup EXIT HUP INT TERM

cp -cR "$setup_tree" "$work/setup"
chmod -R u+w "$work/setup"
rm -f "$work/setup/sources/install.wim"
{
    print -r -- "add '$startnet' '\\Windows\\System32\\ntasi-apple-agx-gpu-catalog.cmd'"
    print -r -- "add '$winpeshl' '\\Windows\\System32\\winpeshl.ini'"
} | wimlib-imagex update "$work/setup/sources/boot.wim" 2 --check >/dev/null
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -J -joliet-long -R \
    -volid NTASI_AGX_CAT -eltorito-alt-boot \
    -e efi/microsoft/boot/efisys_noprompt.bin -no-emul-boot \
    -o "$work/catalog-winpe.iso" "$work/setup" >/dev/null 2>&1

set +e
lockf "$qemu_lock" "$qemu" \
    -machine virt,gic-version=3,its=off -accel hvf -cpu host -smp 4 -m 4G \
    -bios "$firmware" -device ramfb -device qemu-xhci,id=xhci \
    -drive "if=none,id=stage,format=raw,file=${stage_image:A},cache=unsafe" \
    -device usb-storage,drive=stage,removable=on \
    -drive "if=none,id=setup,format=raw,file=${work:A}/catalog-winpe.iso,readonly=on" \
    -device usb-storage,drive=setup,removable=on,bootindex=1 \
    -nic none -serial "file:$work/serial.log" -display none -no-reboot &
qemu_pid=$!
deadline=$(( SECONDS + timeout_seconds ))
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
if (( timed_out || qemu_status != 0 )); then
    cp -f "$work/serial.log" "$project_dir/build/apple-agx-gpu-catalog-last-serial.log" 2>/dev/null || true
    print -u2 "catalog WinPE failed; serial log: $project_dir/build/apple-agx-gpu-catalog-last-serial.log"
    exit 3
fi

attach_output=$(hdiutil attach -nobrowse "$stage_image") || {
    print -u2 'failed to attach AppleAgxGpu stage image'; exit 3
}
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
[[ -n $device ]] || { print -u2 'failed to resolve stage device'; exit 3; }
mount_point=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { mount = $NF } END { print mount }')
[[ -d $mount_point ]] || { print -u2 'stage image did not mount'; exit 3; }
catalog_result=$(tr -d '\r\n[:space:]' < "$mount_point/results/catalog-winpe.result")
[[ $catalog_result == 0 ]] || {
    print -u2 'WinPE catalog generation failed'
    [[ -f "$mount_point/results/make-catalog.log" ]] && \
        tail -80 "$mount_point/results/make-catalog.log" >&2
    exit 3
}
[[ -f "$mount_point/package/AppleAgxGpu.cat" ]] || {
    print -u2 'WinPE did not create AppleAgxGpu.cat'; exit 3
}

"$signer" sign -pkcs12 "$wdk/tools/certificates/OEM_Test_Cert_2017.pfx" \
    -pass '' -ac "$wdk/tools/certificates/OEM_Intermediate_Cert_2017.cer" \
    -h sha256 -n 'Aurora Silicon Apple T6020 AGX GPU catalog' \
    -in "$mount_point/package/AppleAgxGpu.cat" \
    -out "$work/AppleAgxGpu.cat" >/dev/null
mv "$work/AppleAgxGpu.cat" "$mount_point/package/AppleAgxGpu.cat"
cp -f "$mount_point/package/AppleAgxGpu.cat" "$stage/package/AppleAgxGpu.cat"
(cd "$stage" && find . -type f ! -name SHA256SUMS.txt -print0 | \
    LC_ALL=C sort -z | xargs -0 shasum -a 256) > "$stage/SHA256SUMS.txt"
cp -f "$stage/SHA256SUMS.txt" "$mount_point/SHA256SUMS.txt"
sync
hdiutil detach "$device" -force >/dev/null
device=

"$script_dir/verify-apple-agx-gpu-package.sh" "$stage"
print "Signed AppleAgxGpu catalog: $stage/package/AppleAgxGpu.cat"
