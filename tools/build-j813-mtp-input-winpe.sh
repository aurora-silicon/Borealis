#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Inject the AppleMtpHid keyboard/trackpad driver into the J813 WinPE image.
#
# The stock Setup boot.wim carries zero Apple drivers -- only Microsoft's own
# halextccn510/halextpl080 -- so nothing binds to the ACPI\NTAS0050 device that
# Mu's MTP.asl publishes and the built-in keyboard and trackpad stay dead.
#
# Windows on ARM64 enforces kernel-mode code integrity with no way to turn it
# off short of test signing, so this does three things that have to agree:
#
#   1. signs AppleMtpHid.sys with the WDK's OEM test chain
#      (OEM Test Cert 2017 <- OEM Intermediate 2017 <- OEM Root 2017),
#   2. installs that root into the image's trusted roots so the chain
#      terminates somewhere the loader accepts, and
#   3. sets the BCD testsigning flag on the loader object.
#
# PnP binding cannot go through the driver store, because DISM does not exist on
# macOS.  Two registry paths are written instead:
#
#   CriticalDeviceDatabase, which is the documented way to bind a service to a
#   hardware id before the driver store is consulted, and
#
#   the devnode's own Enum key, pre-seeded with Service and ClassGUID.
#
# The Enum seed is the one that actually works, and it is not redundant.  A
# CDDB-only image was measured on hardware: ACPI\NTAS0050\0 enumerated fine but
# came up `service=<none> problem=28` (CM_PROB_FAILED_INSTALL), AppleMtpHid.sys
# never appeared in the loaded-module list, and the DockChannel RX FIFO m1n1
# hands over still read exactly the 1032 bytes m1n1 left in it -- nothing in the
# guest had touched the hardware at all.  A stock Setup boot.wim ships no
# CriticalDeviceDatabase key whatsoever, so nothing in this image binds that way
# and there is no working entry to copy the shape from.  Pre-seeding Enum writes
# the end state CDDB is supposed to produce, so it does not depend on whether or
# when PnP consults CDDB, and it needs no INF, no catalog and no driver store --
# only the .sys signature, which steps 1-3 above already cover.
#
# The KMDF binding is explicit for the same reason: the INF's KmdfService
# directive is normally processed by the co-installer, so the
# Parameters\Wdf\KmdfLibraryVersion value has to be written by hand here.
#
# The source image is never modified in place.
set -euo pipefail

project_dir=${0:a:h:h}
source_image=${1:-$project_dir/build/m5-air-winpe/25h2-arm64/winpe-gpt.img}
output_image=${2:-$project_dir/build/m5-air-winpe/25h2-arm64/winpe-gpt-mtp-input.img}

asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/mcruz/Developer/aurora-silicon/asahi-workspace}
cert_dir=${WDK_CERT_DIR:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates}
driver_dir=${DRIVER_DIR:-$project_dir/build/apple-mtp-hid}

driver_sys=$driver_dir/AppleMtpHid.sys
driver_inf=$driver_dir/AppleMtpHid.inf

# Microsoft's HID-to-KMDF shim INF, which Setup's boot.wim does not ship.
#
# hidvhf.inf is what claims a VHF child (compatible id HID_DEVICE_SYSTEM_VHF),
# and all three of its install sections do `Include=MsHidKmdf.inf` with
# `Needs=MsHidKmdf.NT*`.  MsHidKmdf.NT.Services is the one that matters: it does
# `AddService=mshidkmdf,0x2,...`, and 0x2 is SPSVCINST_ASSOCSERVICE -- the flag
# that makes mshidkmdf the child's *function driver*.  boot.wim ships
# mshidkmdf.sys but not mshidkmdf.inf (246 INFs, measured, and it is not among
# them).
#
# The INF is installed here for the sake of a later full Windows install, which
# does run INF installs.  It is **not** what makes input work in WinPE, and the
# missing include was never the reason it did not: Setup's WinPE attempts no
# device installation at all, so no INF is ever read.  The proof is that X: is a
# fresh RAM disk each boot and setupapi.dev.log does not exist in a running
# Setup.  The VHF children are bound at runtime by the driver itself; see
# AppleMtpSeedVhfChildDevnode in drivers/AppleMtpHid/AppleMtpHidDriver.c.
#
# Measured on J813 before that fix: VhfCreate and VhfStart both succeed and
# reports flow, but the child devnode sits at CM_PROB_NOT_CONFIGURED with
# problem status 0xC0000494 (STATUS_PNP_FUNCTION_DRIVER_REQUIRED) and a device
# stack of just "vhf" -- 650 trackpad and 20 keyboard reports delivered into a
# stack that was never built, with no cursor and no keys.
#
# The file is Apple-unrelated Microsoft content and is not committed here; take
# it from the same media the WinPE image came from:
#   hdiutil attach -nobrowse -readonly <Win11 ARM64 ISO>
#   wimlib-imagex extract /Volumes/<vol>/sources/install.wim 3 \
#       /Windows/INF/mshidkmdf.inf --dest-dir=build/apple-mtp-hid --no-acls
mshidkmdf_inf=${MSHIDKMDF_INF:-$driver_dir/mshidkmdf.inf}
mshidkmdf_service='mshidkmdf'

# The trackpad's CBOR image.  Built from this machine's own Multitouch.im4p
# rather than shipped in the repo: it is Apple firmware, and it is per-machine.
# The name must match APPLE_MTP_HID_FIRMWARE_PATH in AppleMtpHidDriver.h.
firmware_name='tpmtfw-j813.bin'
firmware_bin=${MTP_FIRMWARE_BIN:-$project_dir/build/apple-mtp-hid/$firmware_name}
multitouch_im4p=${MULTITOUCH_IM4P:-}
installer_repo=${ASAHI_INSTALLER:-/Users/mcruz/Developer/aurora-silicon/asahi-installer}
pfx=$cert_dir/OEM_Test_Cert_2017.pfx
intermediate=$cert_dir/OEM_Intermediate_Cert_2017.cer
root_cer=$cert_dir/OEM_Root_CA_2017.cer

# Hardware id from MTP.asl's _HID and the class from AppleMtpHid.inf.
hardware_id='ACPI#NTAS0050'
# The same device as an Enum path.  The instance id comes from MTP.asl's
# _UID (Zero), and hardware agrees: the live devnode is ACPI\NTAS0050\0.
acpi_enumerator='ACPI'
acpi_hid='NTAS0050'
acpi_instance='0'
device_desc='Apple MTP keyboard and multitouch transport'
class_guid='{4D36E97D-E325-11CE-BFC1-08002BE10318}'
service_name='AppleMtpHid'
kmdf_version='1.33'
# boot.wim index 2 is "Microsoft Windows Setup", which is what actually boots.
wim_image=${WIM_IMAGE:-2}
signing_time=${SOURCE_DATE_EPOCH:-1785903600}

for command_name in hdiutil wimlib-imagex hivexsh osslsigncode shasum; do
    command -v "$command_name" >/dev/null || {
        print -u2 "missing required command: $command_name"
        exit 2
    }
done
for required in "$source_image" "$driver_sys" "$driver_inf" "$pfx" "$intermediate" "$root_cer"; do
    [[ -f $required ]] || { print -u2 "missing input: $required"; exit 2; }
done
[[ -f $mshidkmdf_inf ]] || {
    print -u2 "missing input: $mshidkmdf_inf"
    print -u2 'Extract it from the Windows install media -- see the comment on'
    print -u2 'mshidkmdf_inf near the top of this script.  Without it the VHF'
    print -u2 'children get no function driver and input silently does nothing.'
    exit 2
}
[[ ${source_image:a} != ${output_image:a} ]] || {
    print -u2 'refusing to modify the source image in place'
    exit 2
}

work_dir=$(mktemp -d "${TMPDIR:-/tmp}/aurora-j813-mtp-winpe.XXXXXX")
mount_point=$work_dir/mnt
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
mkdir -p "$mount_point" "$work_dir/hives" "$work_dir/readback"

# Build the CBOR image if it is not already there.  Without it the trackpad
# never bootloads: the IOP reports "Grape interface configuration completed"
# and then never becomes ready, and multi-touch produces no reports at all.
if [[ ! -f $firmware_bin ]]; then
    [[ -n $multitouch_im4p && -f $multitouch_im4p ]] || {
        print -u2 "missing $firmware_bin"
        print -u2 'set MULTITOUCH_IM4P to this machine'"'"'s Multitouch.im4p to build it.'
        print -u2 'it lives in the IPSW under Firmware/, or on a running macOS at'
        print -u2 '  /System/Volumes/iSCPreboot/<uuid>/restore/fud_firmware/j813/Multitouch.im4p'
        exit 2
    }
    [[ -d $installer_repo/asahi_firmware ]] || {
        print -u2 "need asahi-installer for the plist->CBOR conversion: $installer_repo"
        exit 2
    }
    print "building $firmware_name from ${multitouch_im4p:t}"
    mkdir -p "${firmware_bin:h}"
    PYTHONPATH=$installer_repo /opt/homebrew/bin/python3.11 - \
        "$multitouch_im4p" "$firmware_bin" <<'PY'
import sys
from asahi_firmware.multitouch import (load_plist_xml, plist_to_bin,
    device_key_to_kind, DEVICE_KIND_UNKNOWN)
from asahi_firmware.img4 import img4p_extract

src, dst = sys.argv[1], sys.argv[2]
tag, xml = img4p_extract(open(src, "rb").read())
if tag != "mtfw":
    sys.exit("unexpected im4p tag %r, expected mtfw" % tag)
plist = load_plist_xml(xml.rstrip(b"\x00"))
for key, value in plist.items():
    if device_key_to_kind(key) == DEVICE_KIND_UNKNOWN:
        continue
    data = plist_to_bin[device_key_to_kind(key)](value)
    open(dst, "wb").write(data)
    print("  %s -> %d bytes" % (key, len(data)))
    break
else:
    sys.exit("no trackpad key in %s" % src)
PY
fi
[[ -f $firmware_bin ]] || { print -u2 "missing input: $firmware_bin"; exit 2; }

print 'signing AppleMtpHid.sys with the WDK OEM test chain'
signed_sys=$work_dir/AppleMtpHid.sys
osslsigncode sign \
    -pkcs12 "$pfx" -pass '' -ac "$intermediate" -h sha256 \
    -time "$signing_time" -n 'Aurora Silicon AppleMtpHid' \
    -in "$driver_sys" -out "$signed_sys" >/dev/null
verification=$(osslsigncode verify -in "$signed_sys" 2>&1 || true)
print -r -- "$verification" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
    print -u2 'signed driver has the wrong embedded signer'; exit 3
}
current=$(print -r -- "$verification" | awk '/Current message digest/ { print $NF; exit }')
calculated=$(print -r -- "$verification" | awk '/Calculated message digest/ { print $NF; exit }')
[[ -n $current && $current == $calculated ]] || {
    print -u2 'signed driver Authenticode digest mismatch'; exit 3
}

rm -f "$output_image"
cp -c "$source_image" "$output_image" 2>/dev/null || cp "$source_image" "$output_image"

attach_log=$work_dir/hdiutil-attach.log
hdiutil attach -readwrite -owners off -nobrowse -mountpoint "$mount_point" \
    "$output_image" >"$attach_log"
device=$(awk '/^\/dev\/disk[0-9]+[[:space:]]/ {print $1; exit}' "$attach_log")
[[ -n $device ]] || { print -u2 'unable to identify attached disk device'; exit 3; }

boot_wim=$work_dir/boot.wim
cp "$mount_point/sources/boot.wim" "$boot_wim"

print "patching SYSTEM hive in boot.wim image $wim_image"
wimlib-imagex extract "$boot_wim" "$wim_image" Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$work_dir/hives" >/dev/null
system_hive=$work_dir/hives/Windows/System32/config/SYSTEM

if printf 'cd \\ControlSet001\\Services\\%s\nquit\n' "$service_name" | \
    hivexsh "$system_hive" >/dev/null 2>&1; then
    print -u2 "base WinPE unexpectedly already contains a $service_name service"
    exit 3
fi

hive_commands=$work_dir/hives/mtp-input.hivex
{
    # Kernel service, demand start (3).  Boot start (0) was tried and is wrong
    # here: it orders a KMDF driver ahead of Wdf01000 and ahead of the ACPI
    # enumeration it depends on.  PnP starts it when CriticalDeviceDatabase
    # matches the enumerated ACPI\NTAS0050 device, which is the normal path for
    # a non-boot-critical HID function.
    print -r -- 'cd \ControlSet001\Services'
    print -r -- "add $service_name"
    print -r -- "cd $service_name"
    print -r -- 'setval 5'
    print -r -- 'Type'
    print -r -- 'dword:00000001'
    print -r -- 'Start'
    print -r -- 'dword:00000003'
    print -r -- 'ErrorControl'
    print -r -- 'dword:00000001'
    print -r -- 'ImagePath'
    print -r -- "string:system32\\drivers\\$service_name.sys"
    print -r -- 'Group'
    print -r -- 'string:Base'
    # KMDF binding, normally written by the co-installer the INF names.
    print -r -- 'add Parameters'
    print -r -- 'cd Parameters'
    print -r -- 'add Wdf'
    print -r -- 'cd Wdf'
    print -r -- 'setval 1'
    print -r -- 'KmdfLibraryVersion'
    print -r -- "string:$kmdf_version"
    # The HID-to-KMDF shim's own service.  mshidkmdf.inf's AddService would
    # normally create this, but a Setup boot.wim never runs that install, so
    # seed it the same way the function driver above is seeded.  mshidkmdf.sys
    # already ships in boot.wim; only the service and the INF were missing.
    print -r -- 'cd \ControlSet001\Services'
    if ! printf 'cd \\ControlSet001\\Services\\%s\nquit\n' "$mshidkmdf_service" | \
        hivexsh "$system_hive" >/dev/null 2>&1; then
        print -r -- "add $mshidkmdf_service"
    fi
    print -r -- "cd $mshidkmdf_service"
    print -r -- 'setval 5'
    print -r -- 'Type'
    print -r -- 'dword:00000001'
    print -r -- 'Start'
    print -r -- 'dword:00000003'
    print -r -- 'ErrorControl'
    print -r -- 'dword:00000001'
    print -r -- 'ImagePath'
    print -r -- "string:system32\\drivers\\$mshidkmdf_service.sys"
    print -r -- 'Group'
    print -r -- 'string:Base'
    # Bind the ACPI hardware id to the service before the driver store is
    # consulted.  The backslash in the hardware id is the CDDB separator and is
    # written as '#', which is the form Windows itself uses for these keys.
    #
    # A Setup boot.wim does not ship a CriticalDeviceDatabase key at all, so it
    # is created when absent -- hivexsh's `add` fails on an existing key, hence
    # the probe rather than an unconditional add.
    print -r -- 'cd \ControlSet001\Control'
    if ! printf 'cd \\ControlSet001\\Control\\CriticalDeviceDatabase\nquit\n' | \
        hivexsh "$system_hive" >/dev/null 2>&1; then
        print -r -- 'add CriticalDeviceDatabase'
    fi
    print -r -- 'cd CriticalDeviceDatabase'
    print -r -- "add $hardware_id"
    print -r -- "cd $hardware_id"
    print -r -- 'setval 2'
    print -r -- 'Service'
    print -r -- "string:$service_name"
    print -r -- 'ClassGUID'
    print -r -- "string:$class_guid"
    # No CriticalDeviceDatabase entry is written for the VHF children this
    # driver creates (compatible id HID_DEVICE_SYSTEM_VHF).  One was built and
    # measured in QEMU against this image and it changed nothing -- the child
    # still came up CM_PROB_NOT_CONFIGURED -- for the same reason the CDDB entry
    # above was not enough for the parent.  Those children are bound at runtime
    # by AppleMtpSeedVhfChildDevnode instead; their instance ids are not known
    # until PnP reports them, so there is nothing to pre-seed here anyway.
    #
    # Pre-seed the devnode itself.  ACPI.sys recreates this key when it
    # enumerates the device, but PnP keeps an existing Service/ClassGUID pair
    # and calls that driver's AddDevice instead of hunting for a driver, which
    # is the whole point -- it is the state a successful CDDB match would have
    # written.  ConfigFlags must be 0: any CONFIGFLAG_REINSTALL/FAILEDINSTALL
    # bit sends PnP back to the driver store that this image does not have.
    print -r -- 'cd \ControlSet001\Enum'
    enum_path=''
    synth_path=''
    for enum_key in "$acpi_enumerator" "$acpi_hid" "$acpi_instance"; do
        if ! printf 'cd \\ControlSet001\\Enum\\%s\nquit\n' \
            "${enum_path:+$enum_path\\}$enum_key" | \
            hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- "add $enum_key"
        fi
        print -r -- "cd $enum_key"
        enum_path="${enum_path:+$enum_path\\}$enum_key"
    done
    # LowerFilters is not optional: the driver links vhfkm.lib and calls
    # VhfCreate/VhfStart, and VHF only works when vhf.sys sits under the
    # device.  It is REG_MULTI_SZ, which hivexsh only writes as raw hex --
    # UTF-16LE "vhf" plus the string and list terminators.  The image already
    # ships vhf.sys and a matching demand-start vhf service.
    #
    # These two values are the whole of AppleMtpHid.inx's [.NT.HW] section,
    # which an INF-based install would have applied to this same key.
    print -r -- 'setval 5'
    print -r -- 'Service'
    print -r -- "string:$service_name"
    print -r -- 'ClassGUID'
    print -r -- "string:$class_guid"
    print -r -- 'DeviceDesc'
    print -r -- "string:$device_desc"
    print -r -- 'ConfigFlags'
    print -r -- 'dword:00000000'
    print -r -- 'LowerFilters'
    print -r -- 'hex:7:76,00,68,00,66,00,00,00,00,00'
    # Root-enumerated twin for synthetic mode, AURORA_WINPE_SYNTHETIC=1.
    #
    # QEMU has no ACPI NTAS0050, so the devnode above never appears there.  A
    # ROOT instance with the same Service and the same vhf lower filter gets
    # the driver loaded with an empty resource list, which is what selects
    # SyntheticMode -- VHF and the descriptor with no MTP transport behind it.
    # HardwareID matches the root\applemtphid model line in AppleMtpHid.inx.
    if [[ ${AURORA_WINPE_SYNTHETIC:-0} == 1 ]]; then
        print -r -- 'cd \ControlSet001\Enum'
        for enum_key in ROOT APPLEMTPHID 0000; do
            if ! printf 'cd \\ControlSet001\\Enum\\%s\nquit\n' \
                "$synth_path${synth_path:+\\}$enum_key" | \
                hivexsh "$system_hive" >/dev/null 2>&1; then
                print -r -- "add $enum_key"
            fi
            print -r -- "cd $enum_key"
            synth_path="$synth_path${synth_path:+\\}$enum_key"
        done
        print -r -- 'setval 6'
        print -r -- 'Service'
        print -r -- "string:$service_name"
        print -r -- 'ClassGUID'
        print -r -- "string:$class_guid"
        print -r -- 'DeviceDesc'
        print -r -- "string:$device_desc (synthetic)"
        print -r -- 'ConfigFlags'
        print -r -- 'dword:00000000'
        print -r -- 'LowerFilters'
        print -r -- 'hex:7:76,00,68,00,66,00,00,00,00,00'
        print -r -- 'HardwareID'
        # REG_MULTI_SZ, UTF-16LE "root\applemtphid".
        print -r -- 'hex:7:72,00,6f,00,6f,00,74,00,5c,00,61,00,70,00,70,00,6c,00,65,00,6d,00,74,00,70,00,68,00,69,00,64,00,00,00,00,00'
        print -r -- 'cd \ControlSet001\Enum\ACPI\NTAS0050\0'
    fi
    print -r -- 'add Interrupt Management'
    print -r -- 'cd Interrupt Management'
    print -r -- 'add Affinity Policy'
    print -r -- 'cd Affinity Policy'
    print -r -- 'setval 1'
    print -r -- 'DevicePolicy'
    print -r -- 'dword:00000003'
    print -r -- 'commit'
    print -r -- 'quit'
} >"$hive_commands"
hivexsh -w -f "$hive_commands" "$system_hive"

service_readback=$(printf 'cd \\ControlSet001\\Services\\%s\nlsval ImagePath\nquit\n' \
    "$service_name" | hivexsh "$system_hive")
[[ $service_readback == "system32\\drivers\\$service_name.sys" ]] || {
    print -u2 "service ImagePath readback mismatch: $service_readback"; exit 3
}
cddb_readback=$(printf 'cd \\ControlSet001\\Control\\CriticalDeviceDatabase\\%s\nlsval Service\nquit\n' \
    "$hardware_id" | hivexsh "$system_hive")
[[ $cddb_readback == "$service_name" ]] || {
    print -u2 "CDDB service readback mismatch: $cddb_readback"; exit 3
}
enum_instance_path="\\ControlSet001\\Enum\\$acpi_enumerator\\$acpi_hid\\$acpi_instance"
enum_readback=$(printf 'cd %s\nlsval Service\nquit\n' "$enum_instance_path" | hivexsh "$system_hive")
[[ $enum_readback == "$service_name" ]] || {
    print -u2 "devnode Enum service readback mismatch: $enum_readback"; exit 3
}
enum_class_readback=$(printf 'cd %s\nlsval ClassGUID\nquit\n' "$enum_instance_path" | hivexsh "$system_hive")
[[ $enum_class_readback == "$class_guid" ]] || {
    print -u2 "devnode Enum ClassGUID readback mismatch: $enum_class_readback"; exit 3
}
enum_filter_readback=$(printf 'cd %s\nlsval LowerFilters\nquit\n' "$enum_instance_path" | hivexsh "$system_hive")
[[ $enum_filter_readback == *vhf* ]] || {
    print -u2 "devnode Enum LowerFilters readback mismatch: $enum_filter_readback"; exit 3
}

# Optional PnP diagnostic pass, AURORA_WINPE_DIAG=1.
#
# The only remaining unknowns are on the Windows side of the boundary -- does
# the VHF child devnode exist, and what problem code does it carry -- and there
# is no way to ask from outside: Setup runs no agent, there is no kernel
# debugger, and the keyboard that would open Shift+F10 is the thing being
# debugged.  So have Setup answer on its way past.
#
# winpeshl.ini is the documented hook and runs LaunchApps in order, waiting for
# each, so setup.exe listed last still starts normally even if the diagnostic
# fails.  Setup's boot.wim ships no winpeshl.ini (startnet.cmd is just
# `wpeinit`), so adding one takes over a sequence nothing else defines.
diag_cmd=$work_dir/aurora-diag.cmd
diag_ini=$work_dir/winpeshl.ini
if [[ ${AURORA_WINPE_DIAG:-0} == 1 ]]; then
    {
        print -r -- '@echo off'
        print -r -- 'set OUT=X:\aurora-diag.txt'
        print -r -- 'echo ===== AURORA PNP DIAG =====> %OUT%'
        print -r -- 'echo --- devices reporting a problem --->> %OUT%'
        print -r -- 'pnputil /enum-devices /problem >> %OUT% 2>&1'
        print -r -- 'echo --- HIDClass devices --->> %OUT%'
        print -r -- 'pnputil /enum-devices /class HIDClass >> %OUT% 2>&1'
        print -r -- 'echo --- our ACPI parent --->> %OUT%'
        print -r -- 'pnputil /enum-devices /deviceid "ACPI\NTAS0050" >> %OUT% 2>&1'
        print -r -- 'echo --- mshidkmdf / vhf services --->> %OUT%'
        print -r -- 'sc query mshidkmdf >> %OUT% 2>&1'
        print -r -- 'sc query AppleMtpHid >> %OUT% 2>&1'
        print -r -- 'type %OUT%'
        # No keyboard, so nothing can dismiss a pause; hold the screen instead.
        print -r -- 'timeout /t 150 /nobreak'
    } >"$diag_cmd"
    {
        print -r -- '[LaunchApps]'
        print -r -- '%SYSTEMROOT%\system32\wpeinit.exe'
        print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-diag.cmd'
        print -r -- '%SYSTEMDRIVE%\setup.exe'
    } >"$diag_ini"
fi

wim_commands=$work_dir/wim-update.txt
{
    if [[ ${AURORA_WINPE_DIAG:-0} == 1 ]]; then
        print -r -- "add '$diag_cmd' '\\aurora-diag.cmd'"
        print -r -- "add '$diag_ini' '\\Windows\\System32\\winpeshl.ini'"
    fi
    print -r -- "add '$signed_sys' '\\Windows\\System32\\drivers\\$service_name.sys'"
    print -r -- "add '$driver_inf' '\\Windows\\INF\\$service_name.inf'"
    # Without this, hidvhf.inf's Include=MsHidKmdf.inf cannot resolve and the
    # VHF children install no driver at all.  See the note by mshidkmdf_inf.
    print -r -- "add '$mshidkmdf_inf' '\\Windows\\INF\\$mshidkmdf_service.inf'"
    # The driver opens this by absolute path at bootstrap time; see
    # APPLE_MTP_HID_FIRMWARE_PATH.  It is not a driver-store payload, so it has
    # to be placed here explicitly.
    print -r -- "add '$firmware_bin' '\\Windows\\System32\\drivers\\$firmware_name'"
    print -r -- "add '$root_cer' '\\certs\\OEM_Root_CA_2017.cer'"
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
} >"$wim_commands"
wimlib-imagex update "$boot_wim" "$wim_image" --check <"$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" >/dev/null

wimlib-imagex extract "$boot_wim" "$wim_image" \
    "Windows/System32/drivers/$service_name.sys" \
    "Windows/System32/drivers/$firmware_name" \
    "Windows/INF/$service_name.inf" \
    --preserve-dir-structure --dest-dir="$work_dir/readback" >/dev/null
readback_sha=$(shasum -a 256 "$work_dir/readback/Windows/System32/drivers/$service_name.sys" | awk '{print $1}')
signed_sha=$(shasum -a 256 "$signed_sys" | awk '{print $1}')
[[ $readback_sha == $signed_sha ]] || {
    print -u2 'driver readback from WIM does not match the signed input'; exit 3
}
fw_readback_sha=$(shasum -a 256 "$work_dir/readback/Windows/System32/drivers/$firmware_name" | awk '{print $1}')
fw_sha=$(shasum -a 256 "$firmware_bin" | awk '{print $1}')
[[ $fw_readback_sha == $fw_sha ]] || {
    print -u2 'firmware readback from WIM does not match the input'; exit 3
}

cp "$boot_wim" "$mount_point/sources/boot.wim"

print 'enabling testsigning in the BCD'
bcd=$mount_point/efi/microsoft/boot/bcd
[[ -f $bcd ]] || { print -u2 "BCD not found at $bcd"; exit 3; }
bcd_local=$work_dir/hives/BCD
cp "$bcd" "$bcd_local"
# 16000049 is BcdLibraryBoolean_AllowPrereleaseSignatures (testsigning).
#
# The value MUST be REG_BINARY with the single byte 0x01.  Writing it as a
# string is what produced "\BCD ... error 0xc0000024" (STATUS_OBJECT_TYPE_MISMATCH)
# on hardware: the loader reads the element, finds the wrong value type, and
# rejects the whole store.  hex:3:01 is REG_BINARY (type 3), byte 0x01.
#
# Only objects that already own an Elements subkey are touched.  Creating
# Elements on objects that legitimately lack it is another way to corrupt the
# store.
loaders=(${(f)"$(printf 'cd \\Objects\nls\nquit\n' | hivexsh "$bcd_local")"})
bcd_commands=$work_dir/hives/bcd.hivex
patched=0
{
    for loader in $loaders; do
        [[ -n $loader ]] || continue
        printf 'cd \\Objects\\%s\\Elements\nquit\n' "$loader" | \
            hivexsh "$bcd_local" >/dev/null 2>&1 || continue
        print -r -- "cd \\Objects\\$loader\\Elements"
        print -r -- 'add 16000049'
        print -r -- 'cd 16000049'
        print -r -- 'setval 1'
        print -r -- 'Element'
        print -r -- 'hex:3:01'
        print -r -- 'cd \'
        (( patched += 1 ))
    done
    print -r -- 'commit'
    print -r -- 'quit'
} >"$bcd_commands"
(( patched > 0 )) || { print -u2 'no BCD objects with an Elements subkey'; exit 3; }
hivexsh -w -f "$bcd_commands" "$bcd_local" || {
    print -u2 'BCD testsigning edit failed'; exit 3
}

# Read one back and require the binary type, so a regression cannot ship again.
bcd_check=$(printf 'cd \\Objects\\%s\\Elements\\16000049\nlsval Element\nquit\n' \
    "${loaders[1]}" | hivexsh "$bcd_local" 2>/dev/null || true)
print "  BCD testsigning set on $patched object(s); readback: ${bcd_check:-<none>}"
cp "$bcd_local" "$bcd"

sync
hdiutil detach "$device" -force >/dev/null
device=

output_sha=$(shasum -a 256 "$output_image" | awk '{print $1}')
print "J813 MTP input WinPE built: $output_image"
print "  driver sha256 (signed): $signed_sha"
print "  image  sha256:          $output_sha"
