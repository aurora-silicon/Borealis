#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a separate, non-mutating J414s WinPE with the full-Windows AppleSerial
# package and authenticated native recovery agent. It never runs QEMU or talks
# to hardware, and it does not alter the active AIC candidate/recovery actions.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_dir=${BASE_WINPE_DIR:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17}
base_wim=${BASE_WINPE_WIM:-$base_dir/boot.wim}
boot_bcd=${WINPE_BOOT_BCD:-$base_dir/runtime/boot-bcd}
serial_stage=${APPLE_SERIAL_STAGE:-$project_dir/build/apple-serial-stage}
key_input=${AURORA_WINPE_SERIAL_KEY_FILE:?set AURORA_WINPE_SERIAL_KEY_FILE to an owner-only file containing 64 hex digits}
key_input=${key_input:A}
output=${1:-$project_dir/build/j414s-serial-recovery-winpe-v1}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
agent_build=$project_dir/build/winpe-serial-agent
agent=$agent_build/aurora-winpe-agent.exe
action=$project_dir/integration/hardware/m2-pro/serial-recovery/launch.cmd
shell=$project_dir/integration/hardware/m2-pro/serial-recovery/winpeshl.ini
verify_serial=$project_dir/tools/internal/driver/verify-apple-serial-package.sh

required=(
    "$base_wim" "$boot_bcd" "$key_input" "$action" "$shell"
    "$verify_serial" "$project_dir/tools/winpe-serial/build-agent-macos.sh"
    "$project_dir/tools/build-winpe-fat-ramdisk.sh"
    "$serial_stage/package/AppleSerial.inf"
    "$serial_stage/package/AppleSerial.sys"
    "$serial_stage/package/AppleSerial.cat"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing serial recovery input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite recovery output: $output"; exit 2; }
for command_name in wimlib-imagex shasum python3; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done

key_mode=$(stat -f '%Lp' "$key_input")
(( (8#$key_mode & 8#077) == 0 )) || {
    print -u2 'recovery key must be owner-only (chmod 600)'; exit 3
}
key_value=$(tr -d '\r\n[:space:]' < "$key_input")
[[ $key_value != *[^0-9a-fA-F]* && ${#key_value} == 64 ]] || {
    print -u2 'recovery key must contain exactly 64 hex digits'; exit 3
}
unset key_value

# The historical stage manifest accidentally includes Finder's .DS_Store.
# Validate the three deployed members against their original manifest pins,
# then run the full signature/PE/INF verifier on an isolated package-only view
# so unrelated Finder metadata cannot invalidate a recovery build.
serial_verify=$(mktemp -d "${TMPDIR:-/tmp}/aurora-serial-verify.XXXXXX")
cleanup() { rm -rf -- "$serial_verify"; }
trap cleanup EXIT HUP INT TERM
mkdir -p "$serial_verify/package"
for member in AppleSerial.inf AppleSerial.sys AppleSerial.cat; do
    expected=$(awk -v path="./package/$member" '$2 == path { print $1 }' \
        "$serial_stage/SHA256SUMS.txt")
    actual=$(shasum -a 256 "$serial_stage/package/$member" | awk '{print $1}')
    [[ -n $expected && $actual == $expected ]] || {
        print -u2 "AppleSerial $member does not match its immutable stage manifest"
        exit 3
    }
    cp -c "$serial_stage/package/$member" "$serial_verify/package/$member"
done
(cd "$serial_verify" && shasum -a 256 package/AppleSerial.inf \
    package/AppleSerial.sys package/AppleSerial.cat | \
    sed 's|  package/|  ./package/|' > SHA256SUMS.txt)
"$verify_serial" "$serial_verify" >/dev/null
"$project_dir/tools/winpe-serial/build-agent-macos.sh" >/dev/null
[[ -f $agent ]] || { print -u2 'native recovery agent build is missing'; exit 3; }
wimlib-imagex info "$base_wim" 2 | grep -Fq 'Architecture:           ARM64' || {
    print -u2 'base recovery WIM index 2 is not ARM64'; exit 3
}
for required_path in Windows/System32/drvload.exe Windows/System32/certutil.exe \
    certs/OEM_Root_CA_2017.cer certs/OEM_Intermediate_Cert_2017.cer \
    certs/OEM_Test_Cert_2017.cer; do
    wimlib-imagex dir "$base_wim" 2 --path="$required_path" >/dev/null || {
        print -u2 "base recovery WIM lacks $required_path"; exit 3
    }
done

mkdir -p "$output/runtime/AuroraRecovery/AppleSerial"
cp -c "$base_wim" "$boot_wim"
cp -c "$serial_stage/package/AppleSerial.inf" \
    "$serial_stage/package/AppleSerial.sys" \
    "$serial_stage/package/AppleSerial.cat" \
    "$output/runtime/AuroraRecovery/AppleSerial/"
cp -c "$agent" "$output/runtime/AuroraRecovery/aurora-winpe-agent.exe"
cp -c "$key_input" "$output/runtime/AuroraRecovery/auth.key"
cp -c "$key_input" "$output/aurora-winpe-recovery.key"
chmod 600 "$output/runtime/AuroraRecovery/auth.key" \
    "$output/aurora-winpe-recovery.key"
python3 - "$action" "$output/runtime/aurora-serial-recovery.cmd" \
    "$shell" "$output/runtime/winpeshl.ini" <<'PY'
from pathlib import Path
import sys
for source, target in ((sys.argv[1], sys.argv[2]), (sys.argv[3], sys.argv[4])):
    text = Path(source).read_text(encoding="utf-8").replace("\r\n", "\n")
    Path(target).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY

wim_commands=$output/wim-update.txt
{
    print -r -- "add '$output/runtime/aurora-serial-recovery.cmd' '\\Windows\\System32\\aurora-serial-recovery.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$output/runtime/AuroraRecovery' '\\AuroraRecovery'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

readback=$output/wim-readback
mkdir -p "$readback"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/aurora-serial-recovery.cmd \
    Windows/System32/winpeshl.ini \
    AuroraRecovery/AppleSerial/AppleSerial.inf \
    AuroraRecovery/AppleSerial/AppleSerial.sys \
    AuroraRecovery/AppleSerial/AppleSerial.cat \
    AuroraRecovery/aurora-winpe-agent.exe AuroraRecovery/auth.key \
    --preserve-dir-structure --dest-dir="$readback" >/dev/null
cmp -s "$readback/Windows/System32/aurora-serial-recovery.cmd" \
    "$output/runtime/aurora-serial-recovery.cmd"
cmp -s "$readback/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
for member in AppleSerial.inf AppleSerial.sys AppleSerial.cat; do
    cmp -s "$readback/AuroraRecovery/AppleSerial/$member" \
        "$serial_stage/package/$member"
done
cmp -s "$readback/AuroraRecovery/aurora-winpe-agent.exe" "$agent"
cmp -s "$readback/AuroraRecovery/auth.key" "$key_input"

WINDOWS_SETUP_TREE=${WINDOWS_SETUP_TREE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon/build/vm/hvf-aic3-driver/iso-tree} \
WINPE_BOOT_BCD="$boot_bcd" "$project_dir/tools/build-winpe-fat-ramdisk.sh" \
    "$boot_wim" "$ramdisk" >/dev/null
{
    print 'J414s authenticated serial recovery WinPE'
    print "base_wim_sha256=$(shasum -a 256 "$base_wim" | awk '{print $1}')"
    print "apple_serial_sys_sha256=$(shasum -a 256 "$serial_stage/package/AppleSerial.sys" | awk '{print $1}')"
    print "agent_sha256=$(shasum -a 256 "$agent" | awk '{print $1}')"
    print "ramdisk_sha256=$(shasum -a 256 "$ramdisk" | awk '{print $1}')"
    print "powershell=$(
        if wimlib-imagex dir "$boot_wim" 2 \
            --path=Windows/System32/WindowsPowerShell/v1.0/powershell.exe \
            >/dev/null 2>&1; then print 1; else print 0; fi
    )"
} > "$output/BUILD-MANIFEST.txt"
chmod 600 "$output/aurora-winpe-recovery.key"
print "J414s serial recovery WinPE ready: $ramdisk"
print "ABG key: $output/aurora-winpe-recovery.key"
shasum -a 256 "$ramdisk" "$boot_wim" "$agent"
cleanup
trap - EXIT HUP INT TERM
