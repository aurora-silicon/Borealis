#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a guarded offline native-AIC HAL candidate installer WinPE image.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_wim=${BASE_WINPE_WIM:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17/boot.wim}
base_ramdisk=${BASE_WINPE_RAMDISK:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17/j414s-aic-hal-recovery-winpe-v17.img}
setup_tree=${WINDOWS_SETUP_TREE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon/build/vm/hvf-aic3-driver/iso-tree}
windows_install_wim=${WINDOWS_INSTALL_WIM:-$setup_tree/sources/install.wim}
candidate_hal=${CANDIDATE_HAL:-$project_dir/build/aic-hal-flat-fastipi-v1/HalExtAppleInterruptController-test-signed.dll}
candidate_sha256=${CANDIDATE_HAL_SHA256:-22ad39d4a65dbd0b233aeb94a3f9f246e71aa2ca04972ec5acd2ab30f837dad4}
recovery_hal=${RECOVERY_HAL:-$project_dir/build/j414s-aic-hal-recovery-winpe-v1/wim-readback/recovery/HalExtAppleInterruptController.dll}
recovery_sha256=${RECOVERY_HAL_SHA256:-1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35}
recovery_certs=${RECOVERY_CERT_DIR:-$project_dir/build/apple-nvme-internal-boot-stage-v6-0.23.0.0/certs}
hal_cert=${HAL_EXTENSION_CERT:-/Users/dj/Developer/Asahi/windows-on-apple-silicon/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates/OEM_HAL_Extension_Test_Cert_2017.cer}
readgate=${RECOVERY_READGATE:-$project_dir/build/j414s-aic-hal-recovery-winpe-v14/wim-readback/readgate/aurora-readgate.exe}
readgate_sha256=${RECOVERY_READGATE_SHA256:-0d8d978010c6d66260c1b464975e902781082c15146468a30bf3736ba620f73f}
output=${1:-$project_dir/build/j414s-aic-hal-candidate-winpe-v2}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
action=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-install.cmd
hold=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-recovery-hold
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-winpeshl.ini
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

required=(
    "$base_wim" "$base_ramdisk" "$setup_tree/efi/boot/bootaa64.efi"
    "$setup_tree/efi/microsoft/boot/bcd" "$setup_tree/boot/boot.sdi"
    "$windows_install_wim" "$candidate_hal" "$recovery_hal" "$readgate"
    "$recovery_certs/OEM_Root_CA_2017.cer"
    "$recovery_certs/OEM_Intermediate_Cert_2017.cer"
    "$recovery_certs/OEM_Test_Cert_2017.cer" "$hal_cert"
    "$action" "$hold" "$shell" "$script_dir/build-winpe-fat-ramdisk.sh"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing candidate input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite candidate output: $output"; exit 2; }
for command_name in wimlib-imagex shasum python3 hdiutil; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

[[ $(shasum -a 256 "$base_wim" | awk '{print $1}') == \
    b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792 ]] || {
    print -u2 'base WinPE WIM is not the hardware-proven image'; exit 3
}
[[ $(shasum -a 256 "$base_ramdisk" | awk '{print $1}') == \
    9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e ]] || {
    print -u2 'base WinPE RAM disk is not the hardware-proven image'; exit 3
}
[[ $(shasum -a 256 "$candidate_hal" | awk '{print $1}') == $candidate_sha256 ]] || {
    print -u2 'candidate HAL does not match the pinned signed artifact'; exit 3
}
[[ $(shasum -a 256 "$recovery_hal" | awk '{print $1}') == $recovery_sha256 ]] || {
    print -u2 'recovery HAL is not the known-good baseline'; exit 3
}
[[ $(shasum -a 256 "$readgate" | awk '{print $1}') == $readgate_sha256 ]] || {
    print -u2 'read gate does not match the pinned hardware-proven binary'; exit 3
}

# OpenSSL rejects the WDK's legacy test root because it omits modern CA basic
# constraints. Verify the embedded signer and Authenticode content digest
# without treating that known policy mismatch as a signature-integrity error.
set +e
signature_output=$($signer verify -in "$candidate_hal" 2>&1)
set -e
print -r -- "$signature_output" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'candidate HAL has the wrong embedded signer'; exit 3
}
current_digest=$(print -r -- "$signature_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$signature_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'candidate HAL Authenticode digest mismatch'; exit 3
}

NTASI_AIC_HAL_ARTIFACT="$candidate_hal" python3 -m unittest -v \
    tests.test_aic_hal_hardware_contract tests.test_native_aic_contract
sh "$project_dir/drivers/AppleAic/tests/run-host-tests.sh"

mkdir -p "$output/runtime" "$output/candidate" "$output/recovery" \
    "$output/readgate" "$output/certs"

# Extract and pin the BCD from the same RAM disk that loaded AppleNvme and
# found the internal J414s ANS disk during hardware recovery.
bcd_device=
ramdisk_device=
cleanup_bcd_mount() {
    [[ -z $bcd_device ]] || hdiutil detach "$bcd_device" >/dev/null 2>&1 || true
    [[ -z $ramdisk_device ]] || hdiutil detach "$ramdisk_device" >/dev/null 2>&1 || true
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
candidate_bcd=$output/runtime/boot-bcd
cp -c "$bcd_mount/efi/microsoft/boot/bcd" "$candidate_bcd"
hdiutil detach "$bcd_device" >/dev/null
bcd_device=
[[ $(shasum -a 256 "$candidate_bcd" | awk '{print $1}') == \
    dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7 ]] || {
    print -u2 'candidate WinPE BCD is not the hardware-proven v11 BCD'; exit 3
}

cp -c "$base_wim" "$boot_wim"
cp -c "$action" "$output/runtime/aic-hal-candidate-install.cmd"
perl -pe 's/\r?\n/\r\n/g' "$shell" > "$output/runtime/winpeshl.ini"
wimlib-imagex extract "$windows_install_wim" 1 Windows/System32/certutil.exe \
    --preserve-dir-structure --dest-dir="$output/tool-extract" >/dev/null
cp -c "$output/tool-extract/Windows/System32/certutil.exe" "$output/runtime/certutil.exe"
cp -c "$candidate_hal" "$output/candidate/HalExtAppleInterruptController.dll"
cp -c "$recovery_hal" "$output/recovery/HalExtAppleInterruptController.dll"
cp -c "$hold" "$output/recovery/HOLD"
cp -c "$readgate" "$output/readgate/aurora-readgate.exe"
cp -c "$recovery_certs"/OEM_Root_CA_2017.cer \
    "$recovery_certs"/OEM_Intermediate_Cert_2017.cer \
    "$recovery_certs"/OEM_Test_Cert_2017.cer "$output/certs/"
cp -c "$hal_cert" "$output/certs/OEM_HAL_Extension_Test_Cert_2017.cer"
manifest=$output/runtime/NTASI-AIC-CANDIDATE.TAG
{
    print 'build=aic-hal-candidate-v2'
    print 'source_commit=aea7061'
    print "candidate_sha256=$candidate_sha256"
    print "baseline_sha256=$recovery_sha256"
    print "readgate_sha256=$readgate_sha256"
} > "$manifest"

wim_commands=$output/wim-update.txt
{
    print -r -- "add '$output/runtime/aic-hal-candidate-install.cmd' '\\Windows\\System32\\aic-hal-candidate-install.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$output/runtime/certutil.exe' '\\Windows\\System32\\certutil.exe'"
    print -r -- "add '$manifest' '\\NTASI-AIC-CANDIDATE.TAG'"
    print -r -- "add '$output/candidate' '\\candidate'"
    print -r -- "add '$output/recovery' '\\recovery'"
    print -r -- "add '$output/readgate' '\\readgate'"
    print -r -- "add '$output/certs' '\\certs'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/aic-hal-candidate-install.cmd \
    Windows/System32/winpeshl.ini Windows/System32/certutil.exe \
    NTASI-AIC-CANDIDATE.TAG \
    candidate/HalExtAppleInterruptController.dll \
    recovery/HalExtAppleInterruptController.dll recovery/HOLD \
    readgate/aurora-readgate.exe \
    certs/OEM_Root_CA_2017.cer certs/OEM_Intermediate_Cert_2017.cer \
    certs/OEM_Test_Cert_2017.cer \
    certs/OEM_HAL_Extension_Test_Cert_2017.cer \
    --preserve-dir-structure --dest-dir="$verify" >/dev/null
cmp -s "$verify/Windows/System32/aic-hal-candidate-install.cmd" "$action"
cmp -s "$verify/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
cmp -s "$verify/Windows/System32/certutil.exe" "$output/runtime/certutil.exe"
cmp -s "$verify/NTASI-AIC-CANDIDATE.TAG" "$manifest"
cmp -s "$verify/candidate/HalExtAppleInterruptController.dll" "$candidate_hal"
cmp -s "$verify/recovery/HalExtAppleInterruptController.dll" "$recovery_hal"
cmp -s "$verify/recovery/HOLD" "$hold"
cmp -s "$verify/readgate/aurora-readgate.exe" "$readgate"
cmp -s "$verify/certs/OEM_Root_CA_2017.cer" "$recovery_certs/OEM_Root_CA_2017.cer"
cmp -s "$verify/certs/OEM_Intermediate_Cert_2017.cer" "$recovery_certs/OEM_Intermediate_Cert_2017.cer"
cmp -s "$verify/certs/OEM_Test_Cert_2017.cer" "$recovery_certs/OEM_Test_Cert_2017.cer"
cmp -s "$verify/certs/OEM_HAL_Extension_Test_Cert_2017.cer" "$hal_cert"
[[ $(shasum -a 256 "$verify/candidate/HalExtAppleInterruptController.dll" | awk '{print $1}') == $candidate_sha256 ]]
[[ $(shasum -a 256 "$verify/recovery/HalExtAppleInterruptController.dll" | awk '{print $1}') == $recovery_sha256 ]]
[[ $(shasum -a 256 "$verify/readgate/aurora-readgate.exe" | awk '{print $1}') == $readgate_sha256 ]]

WINDOWS_SETUP_TREE="$setup_tree" WINPE_BOOT_BCD="$candidate_bcd" \
    "$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk" >/dev/null

# Read the completed GPT/FAT image back, rather than trusting the staging tree
# that produced it. The exact WIM and pinned BCD must be present at the paths
# consumed by Windows Boot Manager and Mu's RAM-disk helper.
ramdisk_plist=$output/runtime/candidate-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$ramdisk" > "$ramdisk_plist"
IFS=$'\t' read -r ramdisk_device ramdisk_mount < <(
    python3 - "$ramdisk_plist" <<'PY'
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
cmp -s "$ramdisk_mount/sources/boot.wim" "$boot_wim"
cmp -s "$ramdisk_mount/efi/microsoft/boot/bcd" "$candidate_bcd"
cmp -s "$ramdisk_mount/efi/microsoft/boot/bootmgfw.efi" \
    "$ramdisk_mount/efi/boot/bootaa64.efi"
hdiutil detach "$ramdisk_device" >/dev/null
ramdisk_device=
print "J414s guarded AIC HAL candidate WinPE ready: $ramdisk"
shasum -a 256 "$ramdisk" "$boot_wim" "$candidate_hal" "$recovery_hal"
