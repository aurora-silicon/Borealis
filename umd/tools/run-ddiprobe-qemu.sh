#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Execute Milestone 0 (umd/README.md §1.6.5) in a throwaway WinPE ARM64 VM:
#
#   Stage A (E2a) -- our UMD's side of the DDI contract, driven by hand.
#   Stage B (E2b) -- D3D11CreateDevice(D3D_DRIVER_TYPE_SOFTWARE) at FL10_0
#                    against Microsoft's OWN ARM64 d3d11.dll, i.e. the live
#                    form of the question §1.6.6 answered statically: will the
#                    D3D11 runtime negotiate down to a D3D10-DDI-only UMD?
#
# The runtime DLLs are extracted from the Win11 25H2 ARM64 install.wim and the
# d3d11.dll sha256 is pinned to the §1.6.6 artifact, so Stage B measures the
# exact binary the static scan measured.  They are staged BESIDE the probe on
# the writable media -- never committed, never injected into the WIM -- because
# the application directory heads the DLL search order and WinPE's System32
# stays untouched.
#
# Follows tools/internal/driver/make-apple-agx-wddm-catalog-qemu.sh, the
# proven WinPE QEMU pattern in this repo.
set -euo pipefail

script_dir=${0:A:h}
umd_dir=${script_dir:h}
project_dir=${umd_dir:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
qemu=${QEMU:-$asahi_root/build/qemu-aic2/qemu-system-aarch64}
firmware=${UEFI_CODE:-$asahi_root/build/vm/hvf-native-gic-smoke/firmware/edk2-aarch64-code.fd}
setup_tree=${WINDOWS_SETUP_TREE:-$asahi_root/build/vm/hvf-aic3-driver/iso-tree}
umd_build=${AURORA_UMD_BUILD_DIR:-$project_dir/build/aurora-umd}
runtime_dir=${AURORA_MS_D3D_RUNTIME:-$project_dir/build/ms-d3d-runtime}
win11_iso=${AURORA_WIN11_ARM64_ISO:-/Users/dj/Developer/Asahi/fedora-mirror/artifacts/windows-arm/Win11_25H2_English_Arm64_v2.iso}
startnet=$project_dir/integration/hardware/m2-pro/umd/ddiprobe-startnet.cmd
winpeshl=$project_dir/integration/hardware/m2-pro/umd/ddiprobe-winpeshl.ini
stage=$project_dir/build/aurora-ddiprobe-stage
stage_image=$project_dir/build/aurora-ddiprobe-stage.dmg
qemu_lock=${QEMU_CATALOG_LOCK:-/tmp/ntasi-qemu-catalog.lock}
timeout_seconds=${QEMU_TIMEOUT_SECONDS:-300}

# The §1.6.6 artifact: Microsoft d3d11.dll, PE32+ Aarch64, from
# Win11_25H2_English_Arm64_v2.iso sources/install.wim image 1.  Stage B is
# only meaningful against the measured runtime, so this is a gate, not advice.
d3d11_sha256=dc97801d879aa22809081375923842c9f9394df5cb81ed2630b9de77c0a24815

for required in "$qemu" "$firmware" "$startnet" "$winpeshl" \
    "$umd_build/AuroraD3D11.dll" "$umd_build/aurora-ddiprobe.exe" \
    "$setup_tree/sources/boot.wim" \
    "$setup_tree/efi/microsoft/boot/efisys_noprompt.bin"; do
    [[ -e $required ]] || { print -u2 "missing input: $required"; exit 2; }
done
command -v lockf >/dev/null || { print -u2 'missing lockf'; exit 2; }
for command_name in wimlib-imagex xorriso hdiutil shasum; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done
[[ $timeout_seconds == <1-> ]] || { print -u2 'QEMU_TIMEOUT_SECONDS must be positive'; exit 2; }

# ---------------------------------------------------------------------------
# 1. The Microsoft runtime DLLs.  Cached in build/ms-d3d-runtime; extracted
#    from the pinned ISO when absent.  DXCore.dll rides along because it is
#    d3d11.dll's one delay-load plausibly touched during adapter work
#    (README §1.6.7).
# ---------------------------------------------------------------------------
extract_runtime() {
    [[ -f $win11_iso ]] || {
        print -u2 "missing $runtime_dir/{d3d11,dxgi,DXCore}.dll and no ISO at"
        print -u2 "  $win11_iso"
        print -u2 'set AURORA_WIN11_ARM64_ISO or populate the cache by hand'
        exit 2
    }
    local attach mount
    mkdir -p "$runtime_dir"
    attach=$(hdiutil attach -nobrowse -readonly "$win11_iso") || exit 3
    mount=$(print -r -- "$attach" | awk -F '\t' \
        'NF >= 3 && $NF ~ /^\/Volumes\// { m = $NF } END { print m }')
    [[ -d $mount ]] || { print -u2 'Win11 ISO did not mount'; exit 3; }
    wimlib-imagex extract "$mount/sources/install.wim" 1 \
        /Windows/System32/d3d11.dll /Windows/System32/dxgi.dll \
        /Windows/System32/DXCore.dll \
        --dest-dir="$runtime_dir" --no-acls --no-attributes >/dev/null
    hdiutil detach "$(print -r -- "$attach" | awk 'NR == 1 { print $1 }')" \
        >/dev/null 2>&1 || true
}
[[ -f $runtime_dir/d3d11.dll && -f $runtime_dir/dxgi.dll && \
   -f $runtime_dir/DXCore.dll ]] || extract_runtime
actual_sha=$(shasum -a 256 "$runtime_dir/d3d11.dll" | awk '{print $1}')
[[ $actual_sha == $d3d11_sha256 ]] || {
    print -u2 "d3d11.dll is not the §1.6.6 artifact:"
    print -u2 "  expected $d3d11_sha256"
    print -u2 "  actual   $actual_sha"
    exit 2
}

# ---------------------------------------------------------------------------
# 2. Stage media: probe + UMD + runtime side by side, plus the TAG the WinPE
#    side searches for.
# ---------------------------------------------------------------------------
rm -rf "$stage" "$stage_image"
mkdir -p "$stage/results"
cp -f "$umd_build/aurora-ddiprobe.exe" "$umd_build/AuroraD3D11.dll" "$stage/"
cp -f "$umd_build/AuroraD3D11_diag.dll" "$stage/" 2>/dev/null || true
cp -f "$runtime_dir/d3d11.dll" "$runtime_dir/dxgi.dll" \
    "$runtime_dir/DXCore.dll" "$stage/"
print 'Aurora Silicon UMD ddiprobe WinPE stage v1' \
    > "$stage/NTASI-AURORA-DDIPROBE-STAGE.TAG"
(cd "$stage" && shasum -a 256 aurora-ddiprobe.exe AuroraD3D11.dll \
    d3d11.dll dxgi.dll DXCore.dll > SHA256SUMS.txt)

stage_mb=$(( $(du -sm "$stage" | awk '{print $1}') + 48 ))
hdiutil create -size "${stage_mb}m" -fs MS-DOS -volname NTASI_DDIP \
    -layout NONE -ov "$stage_image" >/dev/null

device=
mount_point=
qemu_pid=
work=$(mktemp -d "${TMPDIR:-/tmp}/ntasi-aurora-ddiprobe.XXXXXX")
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

attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount_point=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { m = $NF } END { print m }')
[[ -n $device && -d $mount_point ]] || { print -u2 'stage image did not mount'; exit 3; }
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount_point/"
/usr/sbin/dot_clean -m "$mount_point" 2>/dev/null || true
sync
hdiutil detach "$device" -force >/dev/null
device=

# ---------------------------------------------------------------------------
# 3. WinPE boot ISO.  Only winpeshl.ini and the startnet command enter the
#    WIM; every artifact under test stays on the writable media.
# ---------------------------------------------------------------------------
cp -cR "$setup_tree" "$work/setup"
chmod -R u+w "$work/setup"
rm -f "$work/setup/sources/install.wim"
# The Microsoft runtime DLLs go into the WIM's System32 as well as the media:
# gdi32's D3DKMT* exports are forwarders into ext-ms-win-dx-d3dkmt-dxcore-l1
# (MEASURED on the WinPE gdi32: `ForwardedTo: ext-ms-win-dx-d3dkmt-dxcore-
# l1-1-5.#144`), and api-set resolution does not consult the application
# directory -- without DXCore.dll in System32 the whole D3DKMT surface
# resolves to nothing and D3D11CreateDevice fails before touching the UMD.
{
    print -r -- "add '$startnet' '\\Windows\\System32\\ntasi-aurora-ddiprobe.cmd'"
    print -r -- "add '$winpeshl' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$runtime_dir/d3d11.dll' '\\Windows\\System32\\d3d11.dll'"
    print -r -- "add '$runtime_dir/dxgi.dll' '\\Windows\\System32\\dxgi.dll'"
    print -r -- "add '$runtime_dir/DXCore.dll' '\\Windows\\System32\\DXCore.dll'"
} | wimlib-imagex update "$work/setup/sources/boot.wim" 2 --check >/dev/null
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -J -joliet-long -R \
    -volid NTASI_DDIP_PE -eltorito-alt-boot \
    -e efi/microsoft/boot/efisys_noprompt.bin -no-emul-boot \
    -o "$work/ddiprobe-winpe.iso" "$work/setup" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 4. Run.
# ---------------------------------------------------------------------------
set +e
lockf "$qemu_lock" "$qemu" \
    -machine virt,gic-version=3,its=off -accel hvf -cpu host -smp 4 -m 4G \
    -bios "$firmware" -device ramfb -device qemu-xhci,id=xhci \
    -drive "if=none,id=stage,format=raw,file=${stage_image:A},cache=unsafe" \
    -device usb-storage,drive=stage,removable=on \
    -drive "if=none,id=setup,format=raw,file=${work:A}/ddiprobe-winpe.iso,readonly=on" \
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
    cp -f "$work/serial.log" "$project_dir/build/aurora-ddiprobe-last-serial.log" 2>/dev/null || true
    print -u2 "ddiprobe WinPE run failed (timed_out=$timed_out qemu_status=$qemu_status);"
    print -u2 "serial log: $project_dir/build/aurora-ddiprobe-last-serial.log"
    exit 3
fi

# ---------------------------------------------------------------------------
# 5. Read back.  The log is the measurement; keep it whole.
# ---------------------------------------------------------------------------
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount_point=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { m = $NF } END { print m }')
[[ -n $device && -d $mount_point ]] || { print -u2 'result image did not mount'; exit 3; }

result_dir=$project_dir/build/aurora-ddiprobe-results
mkdir -p "$result_dir"
cp -f "$mount_point/results/ddiprobe.log" "$result_dir/ddiprobe.log" 2>/dev/null || {
    print -u2 'WinPE wrote no ddiprobe.log; the probe never ran'
    exit 3
}
for extra in ddiprobe-diag.log ddiprobe-diag.result kmt-diag.log; do
    cp -f "$mount_point/results/$extra" "$result_dir/$extra" 2>/dev/null || true
done
probe_exit=$(tr -d '\r\n[:space:]' < "$mount_point/results/ddiprobe.result" 2>/dev/null || print '')
hdiutil detach "$device" -force >/dev/null
device=

print -r -- "---- ddiprobe.log ($result_dir/ddiprobe.log) ----"
cat "$result_dir/ddiprobe.log"
print -r -- "----"
if [[ -f $result_dir/kmt-diag.log ]]; then
    print -r -- "---- kmt-diag.log (D3DKMT calls the runtime made on the diag DLL) ----"
    cat "$result_dir/kmt-diag.log"
    print -r -- "----"
fi
print -r -- "probe exit code: ${probe_exit:-unknown}"
if grep -q 'AURORA_DDIPROBE_PASS' "$result_dir/ddiprobe.log"; then
    print 'AURORA DDIPROBE: PASS'
    exit 0
fi
print -u2 'AURORA DDIPROBE: FAIL'
exit 1
