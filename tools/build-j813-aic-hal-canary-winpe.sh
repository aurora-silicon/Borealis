#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Add the native AIC3 HAL extension to the J813 WinPE image.
#
# WHAT THIS IS FOR
#
# Windows on this machine runs on a software GIC CPU interface that m1n1
# emulates: every interrupt acknowledge and EOI traps to EL2, ~373,000 of them
# in one measured WinPE boot.  HalExtAppleInterruptController.dll is a real
# Microsoft HAL extension -- the sanctioned vendor extensibility point, so
# Windows itself stays unmodified -- that drives the AIC3 directly instead.
#
# A HAL extension is NOT a PnP driver.  It needs no INF, no catalog, no
# CriticalDeviceDatabase entry and no pre-seeded devnode; all the machinery
# build-j813-mtp-input-winpe.sh needs for AppleMtpHid is irrelevant here.  It
# needs exactly two things:
#
#   1. the DLL at \Windows\System32\HalExtAppleInterruptController.dll, and
#   2. Control\OSExtensionDatabase\VEN_APPL&DEV_0008 with a REG_SZ value named
#      HALExtension (no space) whose data is the BARE MODULE FILENAME.
#
# An NT path such as \SystemRoot\System32\... is not equivalent and is rejected;
# the early loader consumes a module name, not a path.
#
# WHY IT STARTS FROM THE MTP IMAGE
#
# The keyboard and trackpad work in that image, and "input still works" is the
# regression gate for this whole change.  Starting from a stock WinPE would
# make a dead keyboard ambiguous between "native AIC broke input" and "this
# image never had input".  The MTP image also already carries the OEM root and
# the BCD testsigning flag, which is what lets a test-signed extension load at
# all -- so this script adds two things and changes nothing else.
#
# THE ORDER THIS MUST BE DEPLOYED IN
#
# This image is inert unless m1n1 also hands the AIC to EL1, and m1n1 must not
# do that unless firmware publishes the CSRT.  All three have to agree:
#
#   Mu CSRT present   m1n1 hooks   HAL extension   result
#   ---------------   ----------   -------------   ---------------------------
#   no                yes          either          bugcheck 0x5C
#   yes               no           yes             extension owns nothing; the
#                                                  hypervisor still traps
#   yes               yes          no              nobody services interrupts
#   yes               yes          yes             the configuration under test
#
# The source image is never modified in place.
set -euo pipefail

project_dir=${0:a:h:h}
source_image=${1:-$project_dir/build/m5-air-winpe/25h2-arm64/winpe-gpt-mtp-input.img}
output_image=${2:-$project_dir/build/m5-air-winpe/25h2-arm64/winpe-gpt-aic-hal-canary.img}

asahi_root=${AURORA_ASAHI_WORKSPACE:-$project_dir:h/asahi-workspace}
cert_dir=${WDK_CERT_DIR:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates}
hal_dll=${CANDIDATE_HAL:?set CANDIDATE_HAL to the signed HalExtAppleInterruptController.dll}
hal_cert=$cert_dir/OEM_HAL_Extension_Test_Cert_2017.cer

module_name=HalExtAppleInterruptController.dll
osedb_key='VEN_APPL&DEV_0008'
#
# Image 2, not 1.  This boot.wim holds two images -- "Microsoft Windows PE" at
# index 1 and "Microsoft Windows Setup" at index 2 -- and its Boot Index is 2.
# Defaulting to 1 produced an image that built, verified and read back
# perfectly, and booted to bugcheck 0x5C, because every edit had been applied
# to the image that is never booted.  build-j813-mtp-input-winpe.sh uses 2 for
# the same reason.  The assertion below makes the mistake impossible to repeat
# silently rather than relying on this comment.
#
wim_image=${WIM_IMAGE:-2}

for command_name in hdiutil wimlib-imagex hivexsh osslsigncode shasum; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
for required in "$source_image" "$hal_dll" "$hal_cert"; do
    [[ -f $required ]] || { print -u2 "missing canary input: $required"; exit 2; }
done
[[ ! -e $output_image ]] || {
    print -u2 "refusing to overwrite existing image: $output_image"; exit 2
}

#
# Verify the signature before it is buried inside a WIM inside a disk image.
# An unsigned or wrongly signed extension does not fail loudly -- the loader
# declines it and Windows boots normally on the emulated GIC, which looks
# exactly like the extension not being installed at all.
#
signature=$(osslsigncode verify -in "$hal_dll" 2>&1 || true)
print -r -- "$signature" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'candidate HAL has the wrong embedded signer'; exit 3
}
current_digest=$(print -r -- "$signature" | awk '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$signature" | awk '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'candidate HAL Authenticode digest mismatch'; exit 3
}
hal_sha=$(shasum -a 256 "$hal_dll" | awk '{print $1}')

# The driver's own contract tests, including the AIC3 paths this image exercises.
sh "$project_dir/drivers/AppleAic/tests/run-host-tests.sh" >/dev/null

work_dir=$(mktemp -d "${TMPDIR:-/tmp}/j813-aic-hal-canary.XXXXXX")
mount_point=$work_dir/mnt
device=
cleanup() {
    [[ -z $device ]] || hdiutil detach "$device" -force >/dev/null 2>&1 || true
    rm -rf -- "$work_dir"
}
trap cleanup EXIT
mkdir -p "$mount_point" "$work_dir/runtime" "$work_dir/readback"

mkdir -p "${output_image:h}"
cp -c "$source_image" "$output_image" 2>/dev/null || cp "$source_image" "$output_image"

attach_log=$work_dir/hdiutil-attach.log
hdiutil attach -readwrite -owners off -nobrowse -mountpoint "$mount_point" \
    "$output_image" >"$attach_log"
device=$(awk '/^\/dev\/disk[0-9]+[[:space:]]/ {print $1; exit}' "$attach_log")
[[ -n $device ]] || { print -u2 'unable to identify attached disk device'; exit 3; }

boot_wim=$work_dir/boot.wim
cp "$mount_point/sources/boot.wim" "$boot_wim"

# Refuse to patch an image the firmware will not boot. See the wim_image note.
boot_index=$(wimlib-imagex info "$boot_wim" | awk '/^Boot Index:/ {print $3; exit}')
[[ $boot_index == $wim_image ]] || {
    print -u2 "WIM boot index is $boot_index but this build targets image $wim_image;"
    print -u2 'patching a non-booting image yields a canary that changes nothing.'
    exit 3
}

wimlib-imagex extract "$boot_wim" "$wim_image" Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$work_dir/runtime" >/dev/null
system_hive=$work_dir/runtime/Windows/System32/config/SYSTEM

#
# Bind in EVERY control set, not just ControlSet001.
#
# Which set is "current" is chosen by \Select\Current at boot, and a WinPE hive
# that has been through a failed boot can select a different one.  Writing only
# ControlSet001 produces an image that works or does not depending on state
# invisible from here; enumerating is cheap and removes the question.
#
control_sets=(${(f)"$(printf 'cd \\\nls\nquit\n' | hivexsh "$system_hive" | grep -E '^ControlSet[0-9]{3}$')"})
(( ${#control_sets} > 0 )) || { print -u2 'SYSTEM hive has no ControlSetNNN keys'; exit 3; }
print "binding the HAL extension in: ${control_sets[*]}"

#
# An image that already carries the binding is the NORMAL input when swapping
# one HAL build for another -- re-patching the known-good input image is how a
# HAL change gets A/B'd against a boot that already had keyboard and trackpad
# working.  Refusing it outright forced a rebuild from the plain MTP image
# instead, which silently dropped whatever else the known-good image carried
# and produced a boot where AppleMtpHid loaded but never claimed its line.
#
# So: accept an existing key when it already names this exact module (only the
# DLL then needs replacing), and still refuse when it names something else --
# that is a genuinely ambiguous image.
#
already_bound=0
for control_set in $control_sets; do
    if printf 'cd \\%s\\Control\\OSExtensionDatabase\\%s\nquit\n' \
        "$control_set" "$osedb_key" | hivexsh "$system_hive" >/dev/null 2>&1; then
        existing=$(printf 'cd \\%s\\Control\\OSExtensionDatabase\\%s\nlsval HALExtension\nquit\n' \
            "$control_set" "$osedb_key" | hivexsh "$system_hive" 2>/dev/null)
        if [[ $existing != $module_name ]]; then
            print -u2 "$control_set already binds a DIFFERENT HAL extension:"
            print -u2 "  HALExtension=${existing:-<unset>}, expected $module_name"
            exit 3
        fi
        already_bound=1
    fi
done
if (( already_bound )); then
    print "OSEDB key already binds $module_name; replacing the DLL only"
fi

hive_commands=$work_dir/runtime/bind-aic-halext.hivex
{
    for control_set in $control_sets; do
        # hivexsh's `add` fails on an existing key, so OSExtensionDatabase is
        # only created when the control set does not already have one.  A stock
        # Setup WinPE does ship the parent key (Microsoft's own halextccn510
        # and halextpl080 live under it), but that is not worth depending on.
        if ! printf 'cd \\%s\\Control\\OSExtensionDatabase\nquit\n' \
            "$control_set" | hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- "cd \\$control_set\\Control"
            print -r -- 'add OSExtensionDatabase'
        fi
        print -r -- "cd \\$control_set\\Control\\OSExtensionDatabase"
        # Same reason as the parent key above: `add` fails on an existing key,
        # and re-patching an already-bound image is a supported input now.
        if ! printf 'cd \\%s\\Control\\OSExtensionDatabase\\%s\nquit\n' \
            "$control_set" "$osedb_key" | hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- "add $osedb_key"
        fi
        print -r -- "cd $osedb_key"
        print -r -- 'setval 1'
        print -r -- 'HALExtension'
        # A BARE MODULE FILENAME. Not an NT path -- see the header.
        print -r -- "string:$module_name"
        print -r -- 'cd \'
    done
    print -r -- 'commit'
    print -r -- 'quit'
} >"$hive_commands"
hivexsh -w -f "$hive_commands" "$system_hive"

for control_set in $control_sets; do
    binding=$(printf 'cd \\%s\\Control\\OSExtensionDatabase\\%s\nlsval HALExtension\nquit\n' \
        "$control_set" "$osedb_key" | hivexsh "$system_hive")
    [[ $binding == $module_name ]] || {
        print -u2 "$control_set OSEDB readback mismatch: $binding"; exit 3
    }
done

manifest=$work_dir/runtime/NTASI-AIC-CANARY.TAG
{
    print 'build=j813-native-aic3-halext-canary-v1'
    print "hal_sha256=$hal_sha"
    print "source_image=${source_image:t}"
    print "control_sets=${control_sets[*]}"
    print 'internal_storage_write_policy=forbidden'
} >"$manifest"

wim_commands=$work_dir/wim-update.txt
{
    print -r -- "add '$hal_dll' '\\Windows\\System32\\$module_name'"
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
    print -r -- "add '$hal_cert' '\\certs\\OEM_HAL_Extension_Test_Cert_2017.cer'"
    print -r -- "add '$manifest' '\\NTASI-AIC-CANARY.TAG'"
} >"$wim_commands"
wimlib-imagex update "$boot_wim" "$wim_image" --check <"$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" >/dev/null

#
# Read everything back out of the finished WIM.  The hive in particular goes
# through a compression round trip, and a binding that survived the edit but
# not the update would be indistinguishable at boot from never having been
# written.
#
wimlib-imagex extract "$boot_wim" "$wim_image" \
    "Windows/System32/$module_name" Windows/System32/config/SYSTEM \
    NTASI-AIC-CANARY.TAG \
    --preserve-dir-structure --dest-dir="$work_dir/readback" >/dev/null
cmp -s "$work_dir/readback/Windows/System32/$module_name" "$hal_dll" || {
    print -u2 'HAL readback from WIM does not match the signed input'; exit 3
}
for control_set in $control_sets; do
    binding=$(printf 'cd \\%s\\Control\\OSExtensionDatabase\\%s\nlsval HALExtension\nquit\n' \
        "$control_set" "$osedb_key" | \
        hivexsh "$work_dir/readback/Windows/System32/config/SYSTEM")
    [[ $binding == $module_name ]] || {
        print -u2 "$control_set binding changed during WIM update: $binding"; exit 3
    }
done

#
# The readback above proves the WORK copy is correct.  It says nothing about
# the image, and the difference is not academic: a run that passed every check
# above and exited 0 still shipped the PREVIOUS build's boot.wim, which then
# cost a hardware boot and a long misdiagnosis ("the running HAL matches no map
# on disk").  The FAT volume has only ~120 MiB spare against a ~620 MiB WIM, so
# this copy is exactly the step most likely to fail quietly.
#
# Check the space up front, then verify the DLL by reading it back out of the
# FINISHED IMAGE -- the artifact that actually boots.
#
wim_bytes=$(stat -f %z "$boot_wim")
free_bytes=$(( $(df -k "$mount_point" | awk 'NR==2 {print $4}') * 1024 ))
old_bytes=$(stat -f %z "$mount_point/sources/boot.wim")
(( wim_bytes <= free_bytes + old_bytes )) || {
    print -u2 "new boot.wim ($wim_bytes bytes) does not fit: only $free_bytes"
    print -u2 "bytes free plus $old_bytes reclaimable on the image volume."
    exit 3
}
cp "$boot_wim" "$mount_point/sources/boot.wim"
sync
hdiutil detach "$device" -force >/dev/null
device=

verify_mount=$work_dir/verify
verify_log=$work_dir/hdiutil-verify.log
mkdir -p "$verify_mount"
hdiutil attach -readonly -owners off -nobrowse -mountpoint "$verify_mount" \
    "$output_image" >"$verify_log"
device=$(awk '/^\/dev\/disk[0-9]+[[:space:]]/ {print $1; exit}' "$verify_log")
wimlib-imagex extract "$verify_mount/sources/boot.wim" "$wim_image" \
    "Windows/System32/$module_name" \
    --preserve-dir-structure --dest-dir="$work_dir/imageback" >/dev/null
cmp -s "$work_dir/imageback/Windows/System32/$module_name" "$hal_dll" || {
    print -u2 "the HAL inside $output_image is NOT the signed candidate;"
    print -u2 'the boot.wim copy back into the image did not take effect.'
    exit 3
}
hdiutil detach "$device" -force >/dev/null
device=

output_sha=$(shasum -a 256 "$output_image" | awk '{print $1}')
print "J813 native-AIC3 HAL canary WinPE built: $output_image"
print "  HAL   sha256 (signed): $hal_sha"
print "  image sha256:          $output_sha"
print "  bound in:              ${control_sets[*]}"
