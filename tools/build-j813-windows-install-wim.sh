#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Inject AppleNvme + AppleMtpHid into the Windows install.wim, so that the
# INSTALLED Windows can read its own boot volume and has a keyboard.
#
# This is the companion to build-j813-mtp-input-winpe.sh.  That script patches
# Setup's boot.wim, which only gets Windows far enough to run Setup; the image
# Setup then lays down is a stock Microsoft one and knows nothing about this
# machine.  Without this step the install completes and first boot bugchecks
# 0x7B INACCESSIBLE_BOOT_DEVICE, because ACPI\NTAS2003 is the only storage
# controller on a J813 and no Microsoft driver binds to it.
#
# The registry contract is the one already proven on hardware by the WinPE
# script -- service key, CriticalDeviceDatabase entry and a pre-seeded devnode.
# Three things differ here and they are the reason this is a separate script
# rather than a flag on that one:
#
#   1. A fresh install.wim hive has NO CriticalDeviceDatabase key and NO
#      \Enum\ACPI subtree at all -- both are built during Setup's specialize
#      pass.  Measured, not assumed.  So more keys have to be created here than
#      in a WinPE hive, and the probe-before-add logic has to cope with either.
#
#   2. mshidkmdf is already a service in a full Windows image, and its INF, SYS
#      and DriverStore entry all ship.  The WinPE script has to add all of that;
#      adding it here would overwrite Microsoft's own with an older copy.
#
#   3. AppleNvme must be the internal-boot build (sart3_start_type=0).  The
#      readonly-validation build refuses every write with ASC 0x27, which is
#      correct for a diagnostic boot and catastrophic for an install.  The
#      BUILD-MODE.txt assertion below is the gate; do not remove it.
#
# ErrorControl is 1 (Normal), NOT the 3 (Critical) that Microsoft's own
# stornvme carries in this same hive.  Critical means a failed load triggers a
# LastKnownGood rollback and retry, which on a machine whose ONLY storage
# adapter is this driver turns one bad build into a boot loop.  Normal logs the
# failure and continues to the 0x7B, which is diagnosable and recoverable.
#
# The source install.wim is never modified in place.
set -euo pipefail

project_dir=${0:a:h:h}
staging_dir=${AURORA_WINDOWS_STAGING:-/Users/mcruz/Developer/aurora-silicon/OS Images/windows/staging}
source_wim=${1:-$staging_dir/install.wim}
output_wim=${2:-$staging_dir/install-aurora.wim}
wim_image=${WIM_IMAGE:-1}

asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/mcruz/Developer/aurora-silicon/asahi-workspace}
cert_dir=${WDK_CERT_DIR:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates}
pfx=$cert_dir/OEM_Test_Cert_2017.pfx
intermediate=$cert_dir/OEM_Intermediate_Cert_2017.cer
signing_time=${SOURCE_DATE_EPOCH:-1785903600}

# AppleNvme -- the storage adapter.  Service name and ImagePath deliberately
# differ: the INF names the service AppleNvmeSart3 but installs AppleNvme.sys.
ans_driver_dir=${APPLE_NVME_PACKAGE:-$project_dir/build/apple-nvme-internal-boot}
ans_sys=$ans_driver_dir/AppleNvme.sys
ans_inf=$ans_driver_dir/AppleNvme.inf
ans_build_mode=$ans_driver_dir/BUILD-MODE.txt
ans_service_name='AppleNvmeSart3'
ans_image_name='AppleNvme.sys'
ans_acpi_hid='NTAS2003'
ans_acpi_instance='0'
ans_driver_parameter='profile=modern;sart=3'
ans_device_desc='Apple ANS NVMe storage controller'
ans_class_guid='{4D36E97B-E325-11CE-BFC1-08002BE10318}'

# AppleMtpHid -- keyboard and trackpad.  Not boot critical.
mtp_driver_dir=${DRIVER_DIR:-$project_dir/build/apple-mtp-hid}
mtp_sys=$mtp_driver_dir/AppleMtpHid.sys
mtp_inf=$mtp_driver_dir/AppleMtpHid.inf
mtp_service_name='AppleMtpHid'
mtp_acpi_hid='NTAS0050'
mtp_acpi_instance='0'
mtp_class_guid='{4D36E97D-E325-11CE-BFC1-08002BE10318}'
mtp_device_desc='Apple MTP HID transport'
kmdf_version='1.33'
firmware_name='tpmtfw-j813.bin'
firmware_bin=${MTP_FIRMWARE_BIN:-$mtp_driver_dir/$firmware_name}

acpi_enumerator='ACPI'

for command_name in wimlib-imagex hivexsh osslsigncode shasum; do
    whence -p "$command_name" >/dev/null || {
        print -u2 "missing required tool: $command_name"; exit 2
    }
done
for required in "$source_wim" "$ans_sys" "$ans_inf" "$ans_build_mode" \
    "$mtp_sys" "$mtp_inf" "$firmware_bin" "$pfx" "$intermediate"; do
    [[ -f $required ]] || { print -u2 "missing input: $required"; exit 2; }
done

# THE GATE.  A readonly-validation AppleNvme cannot install Windows: its SCSI
# layer answers every WRITE with ASC 0x27 (WRITE PROTECTED), so Setup's file
# copy fails partway through with a disk error and no obvious cause.
grep -Fqx 'mode=internal-boot' "$ans_build_mode" || {
    print -u2 "AppleNvme package is not the internal-boot build: $ans_build_mode"
    print -u2 'rebuild with NTASI_APPLE_NVME_INTERNAL_BOOT=1'
    grep -E '^(mode|write_probe|internal_boot|sart3_start_type)=' "$ans_build_mode" >&2
    exit 3
}
grep -Fqx 'sart3_start_type=0' "$ans_build_mode" || {
    print -u2 'AppleNvme package does not declare sart3_start_type=0'; exit 3
}

work_dir=$(mktemp -d "${TMPDIR:-/tmp}/aurora-j813-install-wim.XXXXXX")
# AURORA_KEEP_WORK=1 keeps the generated hivexsh stream and the extracted hives
# for inspection; a failed readback is very hard to diagnose without them.
if [[ ${AURORA_KEEP_WORK:-0} == 1 ]]; then
    print "work dir kept at $work_dir"
else
    trap 'rm -rf "$work_dir"' EXIT
fi

print 'signing drivers with the WDK OEM test chain'
signed_ans=$work_dir/$ans_image_name
osslsigncode sign \
    -pkcs12 "$pfx" -pass '' -ac "$intermediate" -h sha256 \
    -time "$signing_time" -n 'Aurora Silicon AppleNvme' \
    -in "$ans_sys" -out "$signed_ans" >/dev/null
signed_mtp=$work_dir/$mtp_service_name.sys
osslsigncode sign \
    -pkcs12 "$pfx" -pass '' -ac "$intermediate" -h sha256 \
    -time "$signing_time" -n 'Aurora Silicon AppleMtpHid' \
    -in "$mtp_sys" -out "$signed_mtp" >/dev/null
# osslsigncode verify exits nonzero for an untrusted test chain, which is
# expected and must not be read as a signing failure under pipefail.
for signed_file in "$signed_ans" "$signed_mtp"; do
    verification=$(osslsigncode verify -in "$signed_file" 2>&1 || true)
    print -r -- "$verification" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
        print -u2 "signed driver has the wrong embedded signer: $signed_file"
        exit 3
    }
done

print "copying $source_wim -> $output_wim"
rm -f "$output_wim"
cp -c "$source_wim" "$output_wim" 2>/dev/null || cp "$source_wim" "$output_wim"

print "extracting SYSTEM hive from image $wim_image"
wimlib-imagex extract "$output_wim" "$wim_image" \
    Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$work_dir/hives" >/dev/null 2>&1
system_hive=$work_dir/hives/Windows/System32/config/SYSTEM
[[ -f $system_hive ]] || { print -u2 'SYSTEM hive not found in image'; exit 3; }

for existing in "$ans_service_name" "$mtp_service_name"; do
    if printf 'cd \\ControlSet001\\Services\\%s\nquit\n' "$existing" | \
        hivexsh "$system_hive" >/dev/null 2>&1; then
        print -u2 "install.wim unexpectedly already contains a $existing service"
        exit 3
    fi
done

# hivexsh `add` fails on a key that already exists, and `cd` inside the command
# stream sees only the PRE-EDIT hive -- so a key this script creates cannot be
# probed for later in the same stream.  emit_key() therefore tracks what it has
# already emitted and only probes the on-disk hive for keys it has not touched.
typeset -A created_keys
emit_key() {
    local full_path=$1 parent leaf
    parent=${full_path%\\*}
    leaf=${full_path##*\\}
    if [[ -z ${created_keys[$full_path]:-} ]]; then
        if ! printf 'cd %s\nquit\n' "$full_path" | \
            hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- "cd $parent"
            print -r -- "add $leaf"
        fi
        created_keys[$full_path]=1
    fi
    print -r -- "cd $full_path"
}

hive_commands=$work_dir/install-wim.hivex
{
    # ---- AppleNvme service ------------------------------------------------
    # Boot start (0) and Group "SCSI Miniport", which is byte-for-byte the load
    # order Microsoft's own stornvme carries in this same hive.  A storage
    # adapter that is not present before the disk stack enumerates is not a
    # storage adapter Windows can boot from.
    emit_key "\\ControlSet001\\Services\\$ans_service_name"
    print -r -- 'setval 5'
    print -r -- 'Type'
    print -r -- 'dword:00000001'
    print -r -- 'Start'
    print -r -- 'dword:00000000'
    print -r -- 'ErrorControl'
    print -r -- 'dword:00000001'
    print -r -- 'ImagePath'
    print -r -- "string:system32\\drivers\\$ans_image_name"
    print -r -- 'Group'
    print -r -- 'string:SCSI Miniport'
    # Parameters\Device\DriverParameter IS NOT OPTIONAL.  AppleNvme does not
    # detect its hardware profile from the silicon; it parses it out of
    # StorPort's ArgumentString, which StorPort reads from this value.  With no
    # value the string is NULL, ParseProfile() returns AppleNvmeProfileInvalid
    # and HwFindAdapter returns SP_RETURN_BAD_CONFIG before it looks at a single
    # resource -- measured on J813 as CM_PROB_FAILED_START / 0xC0000182.
    #
    # 0x-PREFIXED ON PURPOSE.  hivexsh parses `dword:` with xstrtol base 0, so a
    # zero-padded literal is read as OCTAL: "00000011" would silently become 9,
    # not 17.  BusType 17 = BusTypeNvme.
    emit_key "\\ControlSet001\\Services\\$ans_service_name\\Parameters"
    print -r -- 'setval 1'
    print -r -- 'BusType'
    print -r -- 'dword:0x11'
    emit_key "\\ControlSet001\\Services\\$ans_service_name\\Parameters\\Device"
    print -r -- 'setval 2'
    print -r -- 'DriverParameter'
    print -r -- "string:$ans_driver_parameter"
    print -r -- 'UncachedExtAlignment'
    print -r -- 'dword:0xe'

    # ---- AppleMtpHid service ----------------------------------------------
    # Demand start (3), unlike the adapter above.  Boot start is WRONG for this
    # one: it orders a KMDF driver ahead of Wdf01000 and ahead of the ACPI
    # enumeration it depends on.  The two drivers differ here for a reason; do
    # not make them consistent.
    emit_key "\\ControlSet001\\Services\\$mtp_service_name"
    print -r -- 'setval 5'
    print -r -- 'Type'
    print -r -- 'dword:00000001'
    print -r -- 'Start'
    print -r -- 'dword:00000003'
    print -r -- 'ErrorControl'
    print -r -- 'dword:00000001'
    print -r -- 'ImagePath'
    print -r -- "string:system32\\drivers\\$mtp_service_name.sys"
    print -r -- 'Group'
    print -r -- 'string:Base'
    # KMDF binding, normally written by the co-installer the INF names.
    emit_key "\\ControlSet001\\Services\\$mtp_service_name\\Parameters"
    emit_key "\\ControlSet001\\Services\\$mtp_service_name\\Parameters\\Wdf"
    print -r -- 'setval 1'
    print -r -- 'KmdfLibraryVersion'
    print -r -- "string:$kmdf_version"

    # ---- CriticalDeviceDatabase -------------------------------------------
    # Binds a hardware id to a service before the driver store is consulted.
    # The backslash in the hardware id is the CDDB separator and is written as
    # '#', which is the form Windows itself uses for these keys.
    emit_key '\ControlSet001\Control\CriticalDeviceDatabase'
    emit_key "\\ControlSet001\\Control\\CriticalDeviceDatabase\\${acpi_enumerator}#${ans_acpi_hid}"
    print -r -- 'setval 2'
    print -r -- 'Service'
    print -r -- "string:$ans_service_name"
    print -r -- 'ClassGUID'
    print -r -- "string:$ans_class_guid"
    emit_key "\\ControlSet001\\Control\\CriticalDeviceDatabase\\${acpi_enumerator}#${mtp_acpi_hid}"
    print -r -- 'setval 2'
    print -r -- 'Service'
    print -r -- "string:$mtp_service_name"
    print -r -- 'ClassGUID'
    print -r -- "string:$mtp_class_guid"

    # ---- pre-seeded devnodes ----------------------------------------------
    # CDDB alone was measured insufficient on this platform: ACPI\NTAS0050\0
    # enumerated but came up service=<none> problem=28 (CM_PROB_FAILED_INSTALL).
    # Writing the devnode's own Service/ClassGUID is the end state a successful
    # CDDB match would have produced, so it does not depend on whether or when
    # PnP consults CDDB.  ConfigFlags must be 0: any CONFIGFLAG_REINSTALL or
    # FAILEDINSTALL bit sends PnP back to a driver store that has no package for
    # these devices.
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator"
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator\\$ans_acpi_hid"
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator\\$ans_acpi_hid\\$ans_acpi_instance"
    print -r -- 'setval 4'
    print -r -- 'Service'
    print -r -- "string:$ans_service_name"
    print -r -- 'ClassGUID'
    print -r -- "string:$ans_class_guid"
    print -r -- 'DeviceDesc'
    print -r -- "string:$ans_device_desc"
    print -r -- 'ConfigFlags'
    print -r -- 'dword:00000000'
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator\\$mtp_acpi_hid"
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator\\$mtp_acpi_hid\\$mtp_acpi_instance"
    print -r -- 'setval 5'
    print -r -- 'Service'
    print -r -- "string:$mtp_service_name"
    print -r -- 'ClassGUID'
    print -r -- "string:$mtp_class_guid"
    print -r -- 'DeviceDesc'
    print -r -- "string:$mtp_device_desc"
    print -r -- 'ConfigFlags'
    print -r -- 'dword:00000000'
    # LowerFilters is not optional, and leaving it out is why the first install
    # booted with a dead keyboard and trackpad.  The driver links vhfkm.lib and
    # calls VhfCreate/VhfStart, and VHF only works when vhf.sys sits under the
    # device.  Measured in the installed Windows on 2026-08-14 without it:
    # the whole MTP bootstrap succeeds (Enable, Firmware, ResetAssert/Release
    # Will+Has, all status=0), then every endpoint fails
    #     VhfCreate -> 0xc00000bb STATUS_NOT_SUPPORTED
    # and stops at VhfCreateStarted without ever reaching VhfLive, so
    # ReportsSubmitted stays 0 while ReportsDropped climbs (1315 in 521
    # interrupts).  The installed image already ships vhf.sys, hidvhf.inf and a
    # demand-start vhf service, so this value is the only thing missing.
    #
    # REG_MULTI_SZ, which hivexsh only writes as raw hex: UTF-16LE "vhf" plus
    # the string and list terminators.  Same encoding as the WinPE script.
    #
    # With ConfigFlags above, these are the whole of AppleMtpHid.inx's [.NT.HW]
    # section, which an INF-based install would have applied to this same key.
    print -r -- 'LowerFilters'
    print -r -- 'hex:7:76,00,68,00,66,00,00,00,00,00'
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator\\$mtp_acpi_hid\\$mtp_acpi_instance\\Interrupt Management"
    emit_key "\\ControlSet001\\Enum\\$acpi_enumerator\\$mtp_acpi_hid\\$mtp_acpi_instance\\Interrupt Management\\Affinity Policy"
    print -r -- 'setval 1'
    print -r -- 'DevicePolicy'
    print -r -- 'dword:00000003'

    # ---- driver diagnostics ------------------------------------------------
    # Routes the drivers' DbgPrintEx(DPFLTR_IHVDRIVER_ID, ...) lines into
    # nt!KdPrintCircularBuffer, which the host can read out of guest memory.
    # Bit 0 only (DPFLTR_ERROR_LEVEL): the buffer is a single 4 KiB ring shared
    # by every IHV driver, and opening every level lets ordinary chatter
    # overwrite the one failure this exists to capture.
    emit_key '\ControlSet001\Control\Session Manager\Debug Print Filter'
    print -r -- 'setval 1'
    print -r -- 'IHVDRIVER'
    print -r -- 'dword:00000001'

    print -r -- 'commit'
    print -r -- 'quit'
} >"$hive_commands"
hivexsh -w -f "$hive_commands" "$system_hive"

print 'verifying the seeded hive'
readback() {
    printf 'cd %s\nlsval %s\nquit\n' "$1" "$2" | hivexsh "$system_hive"
}
assert_value() {
    local got
    # Not `got=$(...)` bare: under `set -e` a failing command substitution in an
    # assignment aborts the script with NO message at all, which is exactly how
    # a missing key presents -- silently, several asserts in.  Capture the
    # failure and name the key instead.
    if ! got=$(readback "$1" "$2" 2>&1); then
        print -u2 -r -- "hive readback FAILED at $1\\$2 (key or value missing): $got"
        exit 3
    fi
    [[ $got == "$3" ]] || {
        print -u2 -r -- "hive readback mismatch at $1\\$2: got '$got' want '$3'"
        exit 3
    }
    # -r, or `print` eats the backslashes: zsh reads \C as a control-character
    # escape, so \ControlSet001 renders as "ntrolSet001".
    print -r -- "  $1\\$2 = $got"
}
assert_value "\\ControlSet001\\Services\\$ans_service_name" ImagePath \
    "system32\\drivers\\$ans_image_name"
assert_value "\\ControlSet001\\Services\\$ans_service_name" Group 'SCSI Miniport'
assert_value "\\ControlSet001\\Services\\$ans_service_name\\Parameters\\Device" \
    DriverParameter "$ans_driver_parameter"
assert_value "\\ControlSet001\\Services\\$mtp_service_name" ImagePath \
    "system32\\drivers\\$mtp_service_name.sys"
assert_value "\\ControlSet001\\Services\\$mtp_service_name\\Parameters\\Wdf" \
    KmdfLibraryVersion "$kmdf_version"
assert_value "\\ControlSet001\\Control\\CriticalDeviceDatabase\\${acpi_enumerator}#${ans_acpi_hid}" \
    Service "$ans_service_name"
assert_value "\\ControlSet001\\Control\\CriticalDeviceDatabase\\${acpi_enumerator}#${mtp_acpi_hid}" \
    Service "$mtp_service_name"
# Substring, not equality: hivexsh renders REG_MULTI_SZ as raw hex and the exact
# spelling is not worth pinning.  Omitting this value entirely is what shipped a
# Windows install with a dead keyboard and trackpad -- VhfCreate returned
# 0xc00000bb STATUS_NOT_SUPPORTED on every endpoint -- so it is asserted here.
mtp_enum_instance_path="\\ControlSet001\\Enum\\$acpi_enumerator\\$mtp_acpi_hid\\$mtp_acpi_instance"
if ! mtp_filter_readback=$(readback "$mtp_enum_instance_path" LowerFilters 2>&1); then
    print -u2 -r -- "hive readback FAILED at $mtp_enum_instance_path\\LowerFilters: $mtp_filter_readback"
    exit 3
fi
[[ $mtp_filter_readback == *76,00,68,00,66,00* || $mtp_filter_readback == *vhf* ]] || {
    print -u2 -r -- "devnode LowerFilters readback mismatch: $mtp_filter_readback"
    exit 3
}
print -r -- "  $mtp_enum_instance_path\\LowerFilters = $mtp_filter_readback"
assert_value "\\ControlSet001\\Enum\\$acpi_enumerator\\$ans_acpi_hid\\$ans_acpi_instance" \
    Service "$ans_service_name"
assert_value "\\ControlSet001\\Enum\\$acpi_enumerator\\$mtp_acpi_hid\\$mtp_acpi_instance" \
    Service "$mtp_service_name"
# Start is a dword; hivexsh prints it in decimal.  0 = boot start, 3 = demand.
assert_value "\\ControlSet001\\Services\\$ans_service_name" Start 0
assert_value "\\ControlSet001\\Services\\$mtp_service_name" Start 3

# ---- testsigning in the BCD the INSTALL will create --------------------------
#
# Both drivers carry the WDK OEM test chain and ARM64 Windows enforces
# kernel-mode code integrity, so the installed system needs testsigning or
# boot-start AppleNvme fails CI and the machine cannot reach its own disk.
# Setup creates that BCD on the ESP it makes, which does not exist yet -- but it
# builds it from this template, so setting the element here is the only place it
# can be done before the fact.
#
# NOT GUARANTEED: whether bcdboot carries a custom element from the template
# into the store it writes is not something this script can prove offline. If
# the installed machine still rejects the drivers, the fallback is to mount the
# new ESP from macOS (it is FAT) and apply this same edit to the real BCD.
print 'enabling testsigning in the BCD template'
wimlib-imagex extract "$output_wim" "$wim_image" \
    Windows/System32/config/BCD-Template \
    --preserve-dir-structure --dest-dir="$work_dir/bcd" >/dev/null 2>&1
bcd_template=$work_dir/bcd/Windows/System32/config/BCD-Template
[[ -f $bcd_template ]] || { print -u2 'BCD-Template not found in image'; exit 3; }

# 16000049 is BcdLibraryBoolean_AllowPrereleaseSignatures (testsigning).
#
# The value MUST be REG_BINARY with the single byte 0x01.  Writing it as a
# string produced "\BCD ... error 0xc0000024" (STATUS_OBJECT_TYPE_MISMATCH) on
# hardware: the loader reads the element, finds the wrong value type, and
# rejects the entire store.  hex:3:01 is REG_BINARY (type 3), byte 0x01.
#
# Only objects that ALREADY own an Elements subkey are touched -- creating
# Elements on an object that legitimately lacks it is another way to corrupt
# the store.
bcd_objects=(${(f)"$(printf 'cd \\Objects\nls\nquit\n' | hivexsh "$bcd_template")"})
bcd_commands=$work_dir/bcd.hivex
bcd_patched=0
{
    for bcd_object in $bcd_objects; do
        [[ -n $bcd_object ]] || continue
        printf 'cd \\Objects\\%s\\Elements\nquit\n' "$bcd_object" | \
            hivexsh "$bcd_template" >/dev/null 2>&1 || continue
        print -r -- "cd \\Objects\\$bcd_object\\Elements"
        if ! printf 'cd \\Objects\\%s\\Elements\\16000049\nquit\n' "$bcd_object" | \
            hivexsh "$bcd_template" >/dev/null 2>&1; then
            print -r -- 'add 16000049'
        fi
        print -r -- 'cd 16000049'
        print -r -- 'setval 1'
        print -r -- 'Element'
        print -r -- 'hex:3:01'
        print -r -- 'cd \'
        (( bcd_patched += 1 ))
    done
    print -r -- 'commit'
    print -r -- 'quit'
} >"$bcd_commands"
(( bcd_patched > 0 )) || { print -u2 'no BCD template objects with an Elements subkey'; exit 3; }
hivexsh -w -f "$bcd_commands" "$bcd_template" || {
    print -u2 'BCD template testsigning edit failed'; exit 3
}
bcd_readback=$(printf 'cd \\Objects\\%s\\Elements\\16000049\nlsval Element\nquit\n' \
    "${bcd_objects[1]}" | hivexsh "$bcd_template" 2>/dev/null || true)
[[ -n $bcd_readback ]] || { print -u2 'BCD template readback empty'; exit 3; }
print "  testsigning set on $bcd_patched template object(s); readback: $bcd_readback"

print 'updating the image'
wim_commands=$work_dir/wim-update.txt
{
    print -r -- "add '$signed_ans' '\\Windows\\System32\\drivers\\$ans_image_name'"
    print -r -- "add '$signed_mtp' '\\Windows\\System32\\drivers\\$mtp_service_name.sys'"
    # The MTP driver opens its firmware by absolute path at bootstrap time; it
    # is not a driver-store payload, so it has to be placed explicitly.
    print -r -- "add '$firmware_bin' '\\Windows\\System32\\drivers\\$firmware_name'"
    print -r -- "add '$ans_inf' '\\Windows\\INF\\AppleNvme.inf'"
    print -r -- "add '$mtp_inf' '\\Windows\\INF\\$mtp_service_name.inf'"
    # mshidkmdf.inf/.sys are NOT added: a full Windows image already ships both
    # plus a DriverStore FileRepository entry, and overwriting Microsoft's copy
    # with the WinPE one would downgrade it.
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
    print -r -- "add '$bcd_template' '\\Windows\\System32\\config\\BCD-Template'"
} >"$wim_commands"
wimlib-imagex update "$output_wim" "$wim_image" --check <"$wim_commands" >/dev/null
wimlib-imagex verify "$output_wim" >/dev/null

print 'verifying what actually landed in the image'
verify_dir=$work_dir/verify
wimlib-imagex extract "$output_wim" "$wim_image" \
    "Windows/System32/drivers/$ans_image_name" \
    "Windows/System32/drivers/$mtp_service_name.sys" \
    "Windows/System32/drivers/$firmware_name" \
    "Windows/System32/config/SYSTEM" \
    --preserve-dir-structure --dest-dir="$verify_dir" >/dev/null 2>&1
for pair in \
    "$signed_ans:$verify_dir/Windows/System32/drivers/$ans_image_name" \
    "$signed_mtp:$verify_dir/Windows/System32/drivers/$mtp_service_name.sys" \
    "$firmware_bin:$verify_dir/Windows/System32/drivers/$firmware_name"; do
    want=$(shasum -a 256 "${pair%%:*}" | cut -d' ' -f1)
    got=$(shasum -a 256 "${pair#*:}" | cut -d' ' -f1)
    [[ $want == $got ]] || {
        print -u2 "image readback mismatch for ${pair%%:*}"; exit 3
    }
    print "  $(basename ${pair%%:*}) sha256 $got"
done
# The hive that came back out of the image must be the one that was verified
# above, not the pre-edit copy.
image_hive=$verify_dir/Windows/System32/config/SYSTEM
image_start=$(printf 'cd \\ControlSet001\\Services\\%s\nlsval Start\nquit\n' \
    "$ans_service_name" | hivexsh "$image_hive")
[[ $image_start == 0 ]] || {
    print -u2 "hive in image does not carry the boot-start ANS service: $image_start"
    exit 3
}

print
print "wrote $output_wim"
print "  image $wim_image: $(wiminfo "$output_wim" "$wim_image" | awk -F': *' '/^Name/{print $2}')"
print "  AppleNvme    $(grep -E '^mode=' "$ans_build_mode")  service $ans_service_name (boot start)"
print "  AppleMtpHid  service $mtp_service_name (demand start)"
print "  install.wim sha256 $(shasum -a 256 "$output_wim" | cut -d' ' -f1)"
print
print 'NOTE: testsigning is set in BCD-Template, which is what Setup builds the'
print 'installed BCD from.  Whether bcdboot carries a custom element through to'
print 'the store it writes is NOT proven -- if the installed machine rejects the'
print 'drivers, mount the new ESP from macOS (it is FAT) and apply the same'
print '16000049 = REG_BINARY 0x01 edit to the real BCD.'
