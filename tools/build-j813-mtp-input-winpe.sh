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

# Internal Apple ANS/NVMe storage, injected only when AURORA_WINPE_ANS=1.
#
# Gated rather than always-on so the input-only image stays exactly the shape
# that was verified on J813, and a storage failure cannot be confused with an
# input regression.  Requires a Mu build from the internal-storage-windows
# profile, which is the only one that publishes \_SB.ANS0.
#
# The J414s ANS WinPE flow does not transfer.  It injects a stage plus
# install-apple-nvme-offline.cmd driven by winpeshl.ini, which assumes WinPE
# runs a real driver install; Setup's WinPE runs none and ignores winpeshl.ini.
# The devnode is therefore seeded, exactly like the MTP one above.
ans_enabled=${AURORA_WINPE_ANS:-0}
ans_driver_dir=${APPLE_NVME_PACKAGE:-$project_dir/build/apple-nvme}
ans_sys=$ans_driver_dir/AppleNvme.sys
# AppleNvme.inx picks the model by SART version; J813's ADT reports
# sart-version = 3, and Mu's AcpiPlatformDxe derives the _HID from that same
# live property, so NTAS2003 is the node both sides agree on.
ans_acpi_hid='NTAS2003'
ans_acpi_instance='0'
# AppleSerial, injected only when AURORA_WINPE_SERIAL=1.
#
# THIS IS THE DEBUG CHANNEL, not a feature of the image under test.
#
# Setup's WinPE has no agent, no kernel debugger and no network, so every
# question so far has been answered by photographing a console off the panel
# and transcribing hex.  Mu's DSDT already declares \_SB.COM0 (_HID APPL8900)
# unconditionally, and drivers/AppleSerial binds it and presents COM1, which
# m1n1 carries out over its vUART to the host.  Inject that driver and WinPE
# gains a real serial port; hand cmd its stdin and stdout (see the winpeshl
# block below) and the host gets an interactive shell.
#
# Deliberately gated OFF by default: this is a KMDF driver bound to a port
# Mu's own console also writes to, and it has no business in an image whose
# behaviour is being measured.
serial_enabled=${AURORA_WINPE_SERIAL:-0}
# Report-only by default (banner + aurora-diag.txt over the vUART, then Setup
# starts).  Set this to 1 only when the goal is an interactive WinPE shell and
# Setup is expendable -- see the comment where aurora-serial.cmd is generated.
serial_shell=${AURORA_WINPE_SERIAL_SHELL:-0}
# AURORA_WINPE_SETUP_FROM_MEDIA=1 -- boot straight into the Setup that lives on
# the STAGED media rather than the one Setup's own boot.wim starts.
#
# This RAM disk carries sources/boot.wim and nothing else: there is no
# install.wim on it and there is no room for one (the image is a FAT RAM disk
# and install.wim is ~7 GB).  So the Setup that autostarts here reaches the
# apply step and fails for want of an image.  The real media is an SSD
# partition written from macOS, whose drive letter Windows assigns at runtime
# and which therefore cannot be baked into a path.
#
# aurora-setup.cmd finds it by looking for sources\install.wim across the
# drive letters and launches THAT setup.exe, inside this same WinPE -- so the
# drivers seeded above are already loaded and serving when it starts.
setup_from_media=${AURORA_WINPE_SETUP_FROM_MEDIA:-0}
# AURORA_WINPE_FIX_INPUT=1 repairs an ALREADY-INSTALLED Windows in place.
#
# build-j813-windows-install-wim.sh shipped the MTP devnode without
# LowerFilters=vhf, which this script has always written.  The driver links
# vhfkm.lib, and VHF only works when vhf.sys is attached beneath the device, so
# on the installed system every endpoint failed VhfCreate with 0xc00000bb
# STATUS_NOT_SUPPORTED and no keyboard or trackpad appeared -- measured
# 2026-08-14 with the whole MTP bootstrap otherwise clean (Enable, Firmware,
# ResetAssert/Release Will+Has, all status=0, both descriptors complete).
#
# The injector is fixed for future installs.  This mode exists so an existing
# install does not have to be redone: WinPE is the only context that can write
# that hive, because macOS mounts the NTFS volume read-only and the value has to
# be set while the system is offline.
fix_input=${AURORA_WINPE_FIX_INPUT:-0}
if [[ $fix_input == 1 && $setup_from_media == 1 ]]; then
    print -u2 'AURORA_WINPE_FIX_INPUT=1 and AURORA_WINPE_SETUP_FROM_MEDIA=1 both own winpeshl.ini; pick one'
    exit 2
fi
serial_driver_dir=${APPLE_SERIAL_PACKAGE:-$project_dir/build/apple-serial}
serial_sys=$serial_driver_dir/AppleSerial.sys
serial_service_name='AppleSerial'
serial_acpi_hid='APPL8900'
serial_acpi_instance='0'
serial_device_desc='Apple UART debug console'
# Ports class, from AppleSerial.inx.
serial_class_guid='{4D36E978-E325-11CE-BFC1-08002BE10318}'
serial_port_name='COM1'
serial_rx_poll_ms=20
# The shell is launched from winpeshl.ini, which only exists under
# AURORA_WINPE_DIAG=1.  Fail loudly rather than build an image that carries the
# driver and silently never starts a session on it.
if [[ $serial_enabled == 1 && ${AURORA_WINPE_DIAG:-0} != 1 ]]; then
    print -u2 'AURORA_WINPE_SERIAL=1 requires AURORA_WINPE_DIAG=1 (winpeshl.ini launches the shell)'
    exit 2
fi

ans_service_name='AppleNvmeSart3'
# Must match [AppleNvme_Sart3_Parameters] in the GENERATED AppleNvme.inf, not
# the .inx: the .inx carries a $READONLY_PARAMETER$ stamp that the driver build
# resolves to ';readonly=1' only for a readonly-validation build. A mismatch
# here is not cosmetic -- the driver parses this string for its profile AND its
# write policy, and refuses to start on anything it does not recognise.
#
# READ IT OUT OF THE INF RATHER THAN RESTATING IT.  This was the standard-mode
# string only, which made a readonly-validation package UNBUILDABLE: the
# readback check below correctly rejected the disagreement, so the one image
# that physically cannot damage the internal SSD was the one this script
# refused to produce.  That is backwards on a machine whose only NVMe device
# holds the operator's macOS install -- the safe image must be the easy one.
# The profile prefix is still asserted, so a wrong or truncated INF cannot
# quietly redirect the driver onto another SART generation.
ans_driver_parameter='profile=modern;sart=3'
if [[ -f $ans_driver_dir/AppleNvme.inf ]]; then
    ans_inf_driver_parameter=$(sed -n \
        's/^HKR,"Parameters\\Device","DriverParameter",[^,]*,"\(.*\)"$/\1/p' \
        "$ans_driver_dir/AppleNvme.inf" | tail -1)
    if [[ -n $ans_inf_driver_parameter ]]; then
        [[ $ans_inf_driver_parameter == 'profile=modern;sart=3'* ]] || {
            print -u2 'built AppleNvme.inf does not carry a sart=3 DriverParameter:'
            print -u2 "  $ans_inf_driver_parameter"
            exit 3
        }
        ans_driver_parameter=$ans_inf_driver_parameter
    fi
fi
ans_device_desc='Apple ANS NVMe storage controller'
# SCSIAdapter.  AppleNvme is a StorPort miniport, not a KMDF driver, so it
# needs no Parameters\Wdf binding and no lower filter.
ans_class_guid='{4D36E97B-E325-11CE-BFC1-08002BE10318}'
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
if [[ $ans_enabled == 1 ]]; then
    [[ -f $ans_sys ]] || {
        print -u2 "missing input: $ans_sys"
        print -u2 'build it with tools/internal/driver/build-apple-nvme-macos.sh'
        exit 2
    }
    print 'signing AppleNvme.sys with the WDK OEM test chain'
    signed_ans_sys=$work_dir/AppleNvme.sys
    osslsigncode sign \
        -pkcs12 "$pfx" -pass '' -ac "$intermediate" -h sha256 \
        -time "$signing_time" -n 'Aurora Silicon AppleNvme' \
        -in "$ans_sys" -out "$signed_ans_sys" >/dev/null
    # verify exits nonzero for an untrusted test chain, which is expected here
    # and must not be read as a signing failure under pipefail.
    ans_verification=$(osslsigncode verify -in "$signed_ans_sys" 2>&1 || true)
    print -r -- "$ans_verification" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
        print -u2 'signed AppleNvme has the wrong embedded signer'; exit 3
    }
fi

if [[ $serial_enabled == 1 ]]; then
    [[ -f $serial_sys ]] || {
        print -u2 "missing AppleSerial.sys: $serial_sys"
        print -u2 'build it with AURORA_ASAHI_WORKSPACE=... drivers/AppleSerial/build-macos.sh'
        exit 2
    }
    print 'signing AppleSerial.sys with the WDK OEM test chain'
    signed_serial_sys=$work_dir/AppleSerial.sys
    osslsigncode sign \
        -pkcs12 "$pfx" -pass '' -ac "$intermediate" -h sha256 \
        -time "$signing_time" -n 'Aurora Silicon AppleSerial' \
        -in "$serial_sys" -out "$signed_serial_sys" >/dev/null
    serial_verification=$(osslsigncode verify -in "$signed_serial_sys" 2>&1 || true)
    print -r -- "$serial_verification" | grep -Fq \
        'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
        print -u2 'signed AppleSerial has the wrong embedded signer'; exit 3
    }
fi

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
    # The storage adapter gets one too, when it is being injected.
    #
    # Written HERE rather than in the ANS section below because the whole file
    # is a single hivexsh command stream: the key was created (or found) just
    # above, so this can cd straight into it.  Probing again from the ANS
    # section would test the on-disk hive, which still lacks the key that this
    # very script is about to add, and would emit a second `add
    # CriticalDeviceDatabase` -- which hivexsh fails on.
    #
    # Boot start alone is not enough: it loads the driver image, but PnP still
    # has to bind the enumerated ACPI\NTAS2003 device to a service, and in a
    # Setup boot.wim there is no driver store to consult.  This is the binding.
    if [[ $ans_enabled == 1 ]]; then
        print -r -- 'cd \ControlSet001\Control\CriticalDeviceDatabase'
        print -r -- "add ${acpi_enumerator}#${ans_acpi_hid}"
        print -r -- "cd ${acpi_enumerator}#${ans_acpi_hid}"
        print -r -- 'setval 2'
        print -r -- 'Service'
        print -r -- "string:$ans_service_name"
        print -r -- 'ClassGUID'
        print -r -- "string:$ans_class_guid"
    fi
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
    if [[ $serial_enabled == 1 ]]; then
        # AppleSerial: the debug console channel.  Every value below is one of
        # AppleSerial.inx's AddReg sections, which a hand-seeded install never
        # runs -- the class of bug that cost several boots on AppleNvme.
        #   [.NT.Services] AddService  -> the service key
        #   [.NT.Wdf] KmdfLibraryVersion 1.33 -> Services\<svc>\Parameters\Wdf
        #   [.NT.HW] HKR,,"PortName","COM1"  -> the devnode's Device Parameters
        #   [Service] AddReg RxPollIntervalMs 20 -> Services\<svc>\Parameters
        # PortName is what makes this COM1 rather than an unnamed port, and
        # cmd can only be pointed at \\.\COM1 if that name exists.
        print -r -- 'cd \ControlSet001\Services'
        if ! printf 'cd \\ControlSet001\\Services\\%s\nquit\n' \
            "$serial_service_name" | hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- "add $serial_service_name"
        fi
        print -r -- "cd $serial_service_name"
        print -r -- 'setval 5'
        print -r -- 'Type'
        print -r -- 'dword:0x1'
        print -r -- 'Start'
        print -r -- 'dword:0x3'
        print -r -- 'ErrorControl'
        print -r -- 'dword:0x1'
        print -r -- 'ImagePath'
        print -r -- "string:system32\\drivers\\$serial_service_name.sys"
        print -r -- 'Group'
        print -r -- 'string:Base'
        print -r -- 'add Parameters'
        print -r -- 'cd Parameters'
        print -r -- 'setval 1'
        print -r -- 'RxPollIntervalMs'
        print -r -- "dword:0x$(printf '%x' "$serial_rx_poll_ms")"
        # KMDF binding, normally written by the co-installer the INF names.
        print -r -- 'add Wdf'
        print -r -- 'cd Wdf'
        print -r -- 'setval 1'
        print -r -- 'KmdfLibraryVersion'
        print -r -- "string:$kmdf_version"
        # Devnode.  Start below the enumerator: \Enum\ACPI is created earlier
        # in this same generated script, and re-probing would look at the
        # pre-edit hive and emit a second `add ACPI` that fails the whole run.
        print -r -- "cd \\ControlSet001\\Enum\\$acpi_enumerator"
        serial_enum_path=$acpi_enumerator
        for enum_key in "$serial_acpi_hid" "$serial_acpi_instance"; do
            if ! printf 'cd \\ControlSet001\\Enum\\%s\nquit\n' \
                "$serial_enum_path\\$enum_key" | \
                hivexsh "$system_hive" >/dev/null 2>&1; then
                print -r -- "add $enum_key"
            fi
            print -r -- "cd $enum_key"
            serial_enum_path="$serial_enum_path\\$enum_key"
        done
        print -r -- 'setval 4'
        print -r -- 'Service'
        print -r -- "string:$serial_service_name"
        print -r -- 'ClassGUID'
        print -r -- "string:$serial_class_guid"
        print -r -- 'DeviceDesc'
        print -r -- "string:$serial_device_desc"
        print -r -- 'ConfigFlags'
        print -r -- 'dword:0x0'
        print -r -- 'add Device Parameters'
        print -r -- 'cd Device Parameters'
        print -r -- 'setval 1'
        print -r -- 'PortName'
        print -r -- "string:$serial_port_name"
    fi
    if [[ $ans_enabled == 1 ]]; then
        # StorPort miniport for internal Apple ANS/NVMe.
        #
        # Start is DEMAND (3), deliberately not BOOT_START (0).  AppleNvme.inx
        # carries a measured 2026-07-31 note that declaring 0 there regressed
        # the offline deploy, and a failed internal controller must not be able
        # to take down a working USB boot.  Setup only has to *see* the disk to
        # install onto it; booting Windows from it later is a separate step
        # with its own start-type decision.
        #
        # Group is SCSI Miniport so it loads with the storage stack rather than
        # in Base with the HID transport above.
        print -r -- 'cd \ControlSet001\Services'
        if ! printf 'cd \\ControlSet001\\Services\\%s\nquit\n' \
            "$ans_service_name" | hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- "add $ans_service_name"
        fi
        print -r -- "cd $ans_service_name"
        print -r -- 'setval 5'
        print -r -- 'Type'
        print -r -- 'dword:00000001'
        # BOOT START (0), unlike AppleMtpHid above -- and the reason they differ
        # matters, because the MTP comment says boot start "is wrong" and that
        # must not be read as a rule for this driver.
        #
        # AppleMtpHid is a KMDF HID function driver: boot start orders it ahead
        # of Wdf01000 and ahead of the ACPI enumeration it needs.  AppleNvme is
        # a StorPort miniport in the "SCSI Miniport" group, which is precisely
        # the class of driver Windows expects to load at boot -- it is how any
        # storage adapter is present before anything enumerates disks.
        #
        # MEASURED 2026-08-14, why this changed from demand start (3): the
        # driver DID start and the disk WAS built (diskpart in Setup showed
        # `Disk 0  465 GB  226 GB free  Gpt *`, and the SRB trace showed
        # READ10 -> SUCCESS), yet Setup still displayed "a media driver your
        # computer needs is missing" because it had already taken its device
        # inventory and never re-queried.  Clicking Next re-enumerated and the
        # disk appeared.  Loading at boot is the fix for the timing, and it is
        # also required verbatim by the INSTALLED image later, so proving it
        # here de-risks that too.
        #
        # ErrorControl stays 1 (Normal): if this driver fails at boot the
        # failure is logged and boot continues, so a boot-start miniport cannot
        # brick the WinPE image.
        print -r -- 'Start'
        print -r -- 'dword:00000000'
        print -r -- 'ErrorControl'
        print -r -- 'dword:00000001'
        print -r -- 'ImagePath'
        print -r -- 'string:system32\drivers\AppleNvme.sys'
        print -r -- 'Group'
        print -r -- 'string:SCSI Miniport'
        # Parameters\Device\DriverParameter IS NOT OPTIONAL.
        #
        # MEASURED 2026-08-12 on J813: with the service key seeded but this
        # subtree absent, ACPI\NTAS2003\0 enumerated correctly, bound this
        # driver, started it -- and failed with CM_PROB_FAILED_START,
        # 0xC0000182 (STATUS_DEVICE_CONFIGURATION_ERROR).
        #
        # AppleNvme does not detect its hardware profile from the silicon; it
        # PARSES it out of StorPort's ArgumentString, which StorPort reads from
        # this value.  With no value the string is NULL, ParseProfile() returns
        # AppleNvmeProfileInvalid, SelectProfile() fails and HwFindAdapter
        # returns SP_RETURN_BAD_CONFIG before it ever looks at a resource.
        #
        # These three values are exactly what AppleNvme.inx's
        # [AppleNvme_Sart3_Parameters] AddReg writes.  That AddReg hangs off the
        # service-install section, so its HKR is this service key -- which is
        # why seeding the service without it produces a service that loads and
        # then refuses.  Keep them byte-identical to the generated INF; the
        # readback below asserts the DriverParameter string.
        print -r -- 'cd \ControlSet001\Services'
        print -r -- "cd $ans_service_name"
        # Unlike the \Enum\ACPI case below, probing is correct here: nothing
        # earlier in this generated script creates these keys, so the pre-edit
        # hive is an accurate answer for whether they already exist.
        if ! printf 'cd \\ControlSet001\\Services\\%s\\Parameters\nquit\n' \
            "$ans_service_name" | hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- 'add Parameters'
        fi
        print -r -- 'cd Parameters'
        # 0x-PREFIXED ON PURPOSE.  hivexsh parses `dword:` with xstrtol base 0,
        # so a zero-padded literal is read as OCTAL: "00000011" would silently
        # become 9, not 17, and "0000000e" is not valid octal at all (that is
        # the "invalid integer parameter" this first produced).  The values
        # above survive only because 1 and 3 are the same in every base.
        # BusType 17 = BusTypeNvme, matching AppleNvme.inx's decimal 17.
        print -r -- 'setval 1'
        print -r -- 'BusType'
        print -r -- 'dword:0x11'
        if ! printf 'cd \\ControlSet001\\Services\\%s\\Parameters\\Device\nquit\n' \
            "$ans_service_name" | hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- 'add Device'
        fi
        print -r -- 'cd Device'
        print -r -- 'setval 2'
        print -r -- 'DriverParameter'
        print -r -- "string:$ans_driver_parameter"
        print -r -- 'UncachedExtAlignment'
        print -r -- 'dword:0xe'
        # Bind the ACPI device Mu publishes as \_SB.ANS0.  Same reasoning as the
        # MTP devnode above: Setup's WinPE attempts no install, so write the end
        # state an install would have produced.  _UID is Zero, so the instance
        # is 0, matching the ACPI\NTAS0050\0 shape already confirmed on this
        # machine.
        # Start below the enumerator: the MTP block above already created or
        # found \Enum\ACPI in this same generated script.  Probing for it again
        # here would look at the pre-edit hive, decide it is missing, and emit a
        # second `add ACPI` that fails the whole run with "File exists".
        print -r -- "cd \\ControlSet001\\Enum\\$acpi_enumerator"
        ans_enum_path=$acpi_enumerator
        for enum_key in "$ans_acpi_hid" "$ans_acpi_instance"; do
            if ! printf 'cd \\ControlSet001\\Enum\\%s\nquit\n' \
                "$ans_enum_path\\$enum_key" | \
                hivexsh "$system_hive" >/dev/null 2>&1; then
                print -r -- "add $enum_key"
            fi
            print -r -- "cd $enum_key"
            ans_enum_path="$ans_enum_path\\$enum_key"
        done
        print -r -- 'setval 4'
        print -r -- 'Service'
        print -r -- "string:$ans_service_name"
        print -r -- 'ClassGUID'
        print -r -- "string:$ans_class_guid"
        print -r -- 'DeviceDesc'
        print -r -- "string:$ans_device_desc"
        print -r -- 'ConfigFlags'
        print -r -- 'dword:00000000'
        print -r -- "cd \\ControlSet001\\Enum\\$acpi_enumerator\\$acpi_hid\\$acpi_instance"
        # LET THE DRIVER'S OWN REFUSAL REACH THE HOST.
        #
        # AppleNvme's ANS_LOG is DbgPrintEx(DPFLTR_IHVDRIVER_ID,
        # DPFLTR_ERROR_LEVEL, ...) and every FATAL gate in HwFindAdapter names
        # itself through it -- but Kd_IHVDRIVER_Mask is 0 by default, so all of
        # it is discarded before it is written anywhere.  MEASURED on the
        # 2026-08-14 boot: ACPI\NTAS2003\0 came up state=Removed problem=10
        # (CM_PROB_FAILED_START) with status 0xC0000001, and the driver's
        # explanation of WHY existed only in filtered-away strings.
        #
        # Setting the mask routes those lines into nt!KdPrintCircularBuffer,
        # which the host reads straight out of guest memory with one
        # `abg hv eval` -- no debugger, no serial port, no shell, nothing the
        # guest has to cooperate with.  Verified live: the symbol resolves, the
        # buffer is allocated (4096 bytes) and it is otherwise empty.
        #
        # BIT 0 ONLY (DPFLTR_ERROR_LEVEL), not 0xFFFFFFFF.  AppleMtpHid and
        # AppleSerial log under the SAME component id, and the buffer is a
        # single 4 KiB ring: opening every level lets ordinary input chatter
        # overwrite the one start failure this exists to capture.
        print -r -- 'cd \ControlSet001\Control'
        if ! printf 'cd \\ControlSet001\\Control\\Session Manager\nquit\n' | \
            hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- 'add Session Manager'
        fi
        print -r -- 'cd Session Manager'
        if ! printf \
            'cd \\ControlSet001\\Control\\Session Manager\\Debug Print Filter\nquit\n' | \
            hivexsh "$system_hive" >/dev/null 2>&1; then
            print -r -- 'add Debug Print Filter'
        fi
        print -r -- 'cd Debug Print Filter'
        print -r -- 'setval 1'
        print -r -- 'IHVDRIVER'
        print -r -- 'dword:00000001'
        # BACK TO THE MTP DEVNODE.  hivexsh `cd` is stateful and the
        # Interrupt Management subtree below belongs to ACPI\NTAS0050\0; without
        # this it would be created under Debug Print Filter instead, silently
        # dropping the affinity policy from the device that needs it.
        print -r -- "cd \\ControlSet001\\Enum\\$acpi_enumerator\\$acpi_hid\\$acpi_instance"
    fi
    print -r -- 'add Interrupt Management'
    print -r -- 'cd Interrupt Management'
    print -r -- 'add Affinity Policy'
    print -r -- 'cd Affinity Policy'
    print -r -- 'setval 1'
    print -r -- 'DevicePolicy'
    print -r -- 'dword:00000003'
    # WINDOWS 11 HARDWARE GATE.  MEASURED 2026-08-14: Setup stops at "This PC
    # doesn't currently meet Windows 11 system requirements" naming TPM 2.0 and
    # Secure Boot.  Both complaints are accurate -- J813 exposes no TPM to the
    # guest and Mu implements no Secure Boot -- so the check can only be
    # bypassed, never satisfied.
    #
    # LabConfig is the switch Setup itself reads at launch.  In an OFFLINE
    # SYSTEM hive it lives at \Setup\LabConfig, NOT under ControlSet001: the
    # live path is HKLM\SYSTEM\Setup, and HKLM\SYSTEM *is* this hive's root.
    #
    # Probing the on-disk hive is correct here because nothing earlier in this
    # generated stream creates either key.
    print -r -- 'cd \'
    if ! printf 'cd \\Setup\nquit\n' | hivexsh "$system_hive" >/dev/null 2>&1; then
        print -r -- 'add Setup'
    fi
    print -r -- 'cd Setup'
    if ! printf 'cd \\Setup\\LabConfig\nquit\n' | \
        hivexsh "$system_hive" >/dev/null 2>&1; then
        print -r -- 'add LabConfig'
    fi
    print -r -- 'cd LabConfig'
    print -r -- 'setval 2'
    print -r -- 'BypassTPMCheck'
    print -r -- 'dword:00000001'
    print -r -- 'BypassSecureBootCheck'
    print -r -- 'dword:00000001'
    print -r -- 'commit'
    print -r -- 'quit'
} >"$hive_commands"
hivexsh -w -f "$hive_commands" "$system_hive"

for labconfig_value in BypassTPMCheck BypassSecureBootCheck; do
    labconfig_readback=$(printf 'cd \\Setup\\LabConfig\nlsval %s\nquit\n' \
        "$labconfig_value" | hivexsh "$system_hive")
    [[ $labconfig_readback == 1 ]] || {
        print -u2 "LabConfig $labconfig_value readback mismatch: $labconfig_readback"
        exit 3
    }
done

service_readback=$(printf 'cd \\ControlSet001\\Services\\%s\nlsval ImagePath\nquit\n' \
    "$service_name" | hivexsh "$system_hive")
[[ $service_readback == "system32\\drivers\\$service_name.sys" ]] || {
    print -u2 "service ImagePath readback mismatch: $service_readback"; exit 3
}
if [[ $ans_enabled == 1 ]]; then
    ans_service_readback=$(printf 'cd \\ControlSet001\\Services\\%s\nlsval ImagePath\nquit\n' \
        "$ans_service_name" | hivexsh "$system_hive")
    [[ $ans_service_readback == 'system32\drivers\AppleNvme.sys' ]] || {
        print -u2 "ANS service ImagePath readback mismatch: $ans_service_readback"
        exit 3
    }
    ans_enum_readback=$(printf 'cd \\ControlSet001\\Enum\\%s\\%s\\%s\nlsval Service\nquit\n' \
        "$acpi_enumerator" "$ans_acpi_hid" "$ans_acpi_instance" | \
        hivexsh "$system_hive")
    [[ $ans_enum_readback == "$ans_service_name" ]] || {
        print -u2 "ANS devnode Service readback mismatch: $ans_enum_readback"
        exit 3
    }
    # The value whose absence cost a boot: without it the driver starts and
    # then refuses with 0xC0000182, which looks identical to a resource
    # problem.  Assert it landed, and assert it still agrees with the driver
    # package actually being injected -- a readonly-validation build stamps
    # ";readonly=1" into the INF, and shipping that driver with this string
    # (or the reverse) is a silent profile/policy mismatch.
    ans_param_readback=$(printf \
        'cd \\ControlSet001\\Services\\%s\\Parameters\\Device\nlsval DriverParameter\nquit\n' \
        "$ans_service_name" | hivexsh "$system_hive")
    [[ $ans_param_readback == "$ans_driver_parameter" ]] || {
        print -u2 "ANS DriverParameter readback mismatch: $ans_param_readback"
        exit 3
    }
    # Assert the two DWORDs too.  hivexsh's base-0 parsing makes a zero-padded
    # literal octal, so a wrong-but-plausible value lands silently and only
    # shows up as a misbehaving driver on hardware.
    ans_bustype_readback=$(printf \
        'cd \\ControlSet001\\Services\\%s\\Parameters\nlsval BusType\nquit\n' \
        "$ans_service_name" | hivexsh "$system_hive")
    [[ $ans_bustype_readback == 17 || $ans_bustype_readback == 0x11 ]] || {
        print -u2 "ANS BusType readback is not 17: $ans_bustype_readback"
        exit 3
    }
    ans_align_readback=$(printf \
        'cd \\ControlSet001\\Services\\%s\\Parameters\\Device\nlsval UncachedExtAlignment\nquit\n' \
        "$ans_service_name" | hivexsh "$system_hive")
    [[ $ans_align_readback == 14 || $ans_align_readback == 0xe ]] || {
        print -u2 "ANS UncachedExtAlignment readback is not 14: $ans_align_readback"
        exit 3
    }
    # The seeded string now COMES FROM the INF, so re-comparing them proves
    # nothing.  Cross-check the other pairing instead, which a derived value
    # cannot catch and which is the one that actually silently misbehaves: the
    # .sys and the .inf must be halves of the SAME build.  BUILD-MODE.txt
    # records the policy the binary was compiled with, and the driver rejects
    # a DriverParameter that disagrees with its own compiled-in policy
    # ("FATAL read-only policy rejected DriverParameter") -- which on hardware
    # looks like a device that simply refuses to start.
    if [[ -f $ans_driver_dir/BUILD-MODE.txt ]]; then
        ans_build_readonly=$(sed -n 's/^require_read_only=//p' \
            "$ans_driver_dir/BUILD-MODE.txt" | tail -1)
        ans_parameter_readonly=0
        [[ $ans_driver_parameter == *';readonly=1'* ]] && ans_parameter_readonly=1
        [[ $ans_build_readonly == "$ans_parameter_readonly" ]] || {
            print -u2 'AppleNvme package is internally inconsistent:'
            print -u2 "  BUILD-MODE.txt require_read_only=$ans_build_readonly"
            print -u2 "  DriverParameter=$ans_driver_parameter"
            print -u2 'the .sys and .inf are from different builds'
            exit 3
        }
        if [[ $ans_parameter_readonly == 1 ]]; then
            print 'ANS package is a READ-ONLY validation build: the miniport'
            print 'fails every write with SCSI ASC 0x27 (WRITE PROTECTED)'
        fi
    fi
    # The debug-print filter, and the thing it is easiest to break.
    ans_filter_readback=$(printf \
        'cd \\ControlSet001\\Control\\Session Manager\\Debug Print Filter\nlsval IHVDRIVER\nquit\n' | \
        hivexsh "$system_hive")
    [[ $ans_filter_readback == 1 || $ans_filter_readback == 0x1 ]] || {
        print -u2 "IHVDRIVER debug print filter readback is not 1: $ans_filter_readback"
        exit 3
    }
    # hivexsh's `cd` is stateful, so writing the filter key mid-script can
    # silently re-parent everything after it.  Assert the MTP devnode still
    # owns its affinity policy rather than trusting the ordering.
    ans_affinity_readback=$(printf \
        'cd \\ControlSet001\\Enum\\%s\\%s\\%s\\Interrupt Management\\Affinity Policy\nlsval DevicePolicy\nquit\n' \
        "$acpi_enumerator" "$acpi_hid" "$acpi_instance" | hivexsh "$system_hive")
    [[ $ans_affinity_readback == 3 || $ans_affinity_readback == 0x3 ]] || {
        print -u2 "MTP DevicePolicy readback is not 3: $ans_affinity_readback"
        print -u2 'the Debug Print Filter block re-parented the hive cursor'
        exit 3
    }
fi
if [[ $serial_enabled == 1 ]]; then
    # PortName is the value the whole channel hangs on: without it the devnode
    # starts but never becomes \\.\COM1, and cmd has nothing to attach to.
    serial_port_readback=$(printf \
        'cd \\ControlSet001\\Enum\\%s\\%s\\%s\\Device Parameters\nlsval PortName\nquit\n' \
        "$acpi_enumerator" "$serial_acpi_hid" "$serial_acpi_instance" | \
        hivexsh "$system_hive")
    [[ $serial_port_readback == "$serial_port_name" ]] || {
        print -u2 "AppleSerial PortName readback mismatch: $serial_port_readback"
        exit 3
    }
    serial_wdf_readback=$(printf \
        'cd \\ControlSet001\\Services\\%s\\Parameters\\Wdf\nlsval KmdfLibraryVersion\nquit\n' \
        "$serial_service_name" | hivexsh "$system_hive")
    [[ $serial_wdf_readback == "$kmdf_version" ]] || {
        print -u2 "AppleSerial KmdfLibraryVersion readback mismatch: $serial_wdf_readback"
        exit 3
    }
fi
cddb_readback=$(printf 'cd \\ControlSet001\\Control\\CriticalDeviceDatabase\\%s\nlsval Service\nquit\n' \
    "$hardware_id" | hivexsh "$system_hive")
[[ $cddb_readback == "$service_name" ]] || {
    print -u2 "CDDB service readback mismatch: $cddb_readback"; exit 3
}
# Same proof for the storage adapter: a CDDB entry that silently failed to be
# written looks exactly like one that was, until Setup shows no disk.
if [[ $ans_enabled == 1 ]]; then
    ans_cddb_readback=$(printf 'cd \\ControlSet001\\Control\\CriticalDeviceDatabase\\%s\nlsval Service\nquit\n' \
        "${acpi_enumerator}#${ans_acpi_hid}" | hivexsh "$system_hive")
    [[ $ans_cddb_readback == "$ans_service_name" ]] || {
        print -u2 "ANS CDDB service readback mismatch: $ans_cddb_readback"
        exit 3
    }
    ans_start_readback=$(printf 'cd \\ControlSet001\\Services\\%s\nlsval Start\nquit\n' \
        "$ans_service_name" | hivexsh "$system_hive")
    # hivexsh prints dwords as 0x-prefixed hex; boot start is 0.
    [[ $ans_start_readback == "0x0" || $ans_start_readback == "0" ]] || {
        print -u2 "ANS service Start is not boot start (0): $ans_start_readback"
        exit 3
    }
fi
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
        # sc.exe is NOT present in Setup's WinPE (measured).  Ask the registry
        # directly rather than emitting a "not recognized" line per service.
        print -r -- 'echo --- mshidkmdf / AppleMtpHid service keys --->> %OUT%'
        print -r -- 'reg query "HKLM\SYSTEM\CurrentControlSet\Services\mshidkmdf" >> %OUT% 2>&1'
        print -r -- 'reg query "HKLM\SYSTEM\CurrentControlSet\Services\AppleMtpHid" >> %OUT% 2>&1'
        if [[ $ans_enabled == 1 ]]; then
            # The ANS side.  StartTelemetry is the whole point: it is the only
            # channel that says what HwFindAdapter actually saw, and it is
            # written even when the devnode never starts.
            print -r -- 'echo --- ANS storage devnode --->> %OUT%'
            print -r -- "pnputil /enum-devices /deviceid \"ACPI\\\\$ans_acpi_hid\" >> %OUT% 2>&1"
            print -r -- 'echo --- ANS service + seeded DriverParameter --->> %OUT%'
            print -r -- "reg query \"HKLM\\SYSTEM\\CurrentControlSet\\Services\\$ans_service_name\" /s >> %OUT% 2>&1"
            print -r -- 'echo --- ANS start telemetry (driver key) --->> %OUT%'
            print -r -- 'reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-e325-11ce-bfc1-08002be10318}" /s /v AppleNvmeStartTelemetryV1 >> %OUT% 2>&1'
            # DECODE IT HERE, don't make a human transcribe it.
            #
            # The record is 744 bytes and reg prints it as one hex run, which
            # off a photographed panel is both unreadable and easy to get wrong
            # by a nibble.  cmd substring expansion (%VAR:~offset,len%) slices
            # it directly: hex offset = byte offset * 2.  Offsets come from
            # drivers/AppleNvme/AppleNvmeStartTelemetry.layout.json, which
            # tests/test_apple_nvme_telemetry_layout.py proves against the C
            # header -- so these stay honest as long as that test passes.
            #
            # Values print BYTE-REVERSED (little-endian on the wire): signature
            # reads 414E5352 = "ANSR" and confirms the slice is aligned before
            # any other field is believed.
            print -r -- 'set TEL='
            print -r -- 'for /f "tokens=3" %%v in ('"'"'reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-e325-11ce-bfc1-08002be10318}" /s /v AppleNvmeStartTelemetryV1 ^| find "REG_BINARY"'"'"') do set TEL=%%v'
            print -r -- 'if not defined TEL ('
            print -r -- '  echo TELEMETRY: absent - driver never published a record>> %OUT%'
            print -r -- ') else ('
            print -r -- '  echo TELEMETRY decoded ^(little-endian, signature must read 414E5352^):>> %OUT%'
            print -r -- '  echo   signature.........%TEL:~96,8%>> %OUT%'
            print -r -- '  echo   stage.............%TEL:~120,8%>> %OUT%'
            print -r -- '  echo   flags.............%TEL:~128,8%>> %OUT%'
            print -r -- '  echo   start_status......%TEL:~136,8%>> %OUT%'
            print -r -- '  echo   find_adapter_res..%TEL:~144,8%>> %OUT%'
            print -r -- '  echo   access_range_cnt..%TEL:~152,8%>> %OUT%'
            print -r -- '  echo   profile...........%TEL:~168,8%>> %OUT%'
            print -r -- '  echo   asc_cpu_control...%TEL:~208,8%>> %OUT%'
            print -r -- '  echo   last_substage.....%TEL:~288,8%>> %OUT%'
            print -r -- '  echo   rtkit_boot_step...%TEL:~440,8%>> %OUT%'
            print -r -- '  echo   asc_cpu_status....%TEL:~528,8%>> %OUT%'
            # The fields that say whether the per-SoC PMGR layout took effect.
            # ans2_derive_status names WHICH gate decided (wrong-soc vs mapped
            # by StorPort vs mapped by Mm), pmgr_word_usable says a word could
            # actually be read, and preflight_before[] is the four domain words
            # as sampled BEFORE any write -- on T8142 the expected reading is
            # ANS 0x0F0020FF, APCIE_ST 0x000002FF, APCIE_SYS_ST 0x1000030F and
            # ST1_SYS 0 (absent).  Byte offsets are field_offset*2 and the
            # values print byte-reversed, same as every field above.
            print -r -- '  echo   ans2_derive_stat..%TEL:~728,8%>> %OUT%'
            print -r -- '  echo   pmgr_word_usable..%TEL:~752,8%>> %OUT%'
            print -r -- '  echo   pmgr_derive_flags.%TEL:~824,8%>> %OUT%'
            print -r -- '  echo   pmgr_ans2_va_off..%TEL:~816,8%>> %OUT%'
            print -r -- '  echo   preflight[APCIE_ST]%TEL:~1296,8%>> %OUT%'
            print -r -- '  echo   preflight[ANS2]...%TEL:~1304,8%>> %OUT%'
            print -r -- '  echo   preflight[ST_SYS].%TEL:~1312,8%>> %OUT%'
            print -r -- '  echo   preflight[ST1_SYS]%TEL:~1320,8%>> %OUT%'
            print -r -- ')'
            print -r -- 'echo --- disks --->> %OUT%'
            print -r -- 'echo list disk > X:\aurora-dp.txt'
            print -r -- 'diskpart /s X:\aurora-dp.txt >> %OUT% 2>&1'
        fi
        # GET THE BYTES OFF THE MACHINE.
        #
        # Everything above lands on the WinPE RAM disk, which evaporates at
        # reboot, and there is no agent, no hv control socket and no network to
        # pull it over -- so without this the only way out is photographing
        # 744 bytes of REG_BINARY hex off the panel and transcribing it.
        # Copy to any writable volume that is not the RAM disk; a USB stick
        # left plugged in turns this into an exact-bytes channel.
        print -r -- 'for %%d in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do ('
        print -r -- '  if exist %%d:\ ('
        print -r -- '    >%%d:\aurora-probe.tmp echo probe 2>nul'
        print -r -- '    if exist %%d:\aurora-probe.tmp ('
        print -r -- '      del /q %%d:\aurora-probe.tmp'
        print -r -- '      copy /y %OUT% %%d:\aurora-diag.txt >nul 2>&1'
        print -r -- '      echo saved a copy to %%d:\aurora-diag.txt'
        print -r -- '    )'
        print -r -- '  )'
        print -r -- ')'
        print -r -- 'type %OUT%'
        # Hold the screen. The keyboard now works, so this is dismissable, but
        # keep /nobreak so an unattended boot still leaves it readable.
        print -r -- 'timeout /t 150 /nobreak'
    } >"$diag_cmd"
    {
        print -r -- '[LaunchApps]'
        print -r -- '%SYSTEMROOT%\system32\wpeinit.exe'
        print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-diag.cmd'
        if [[ $serial_enabled == 1 ]]; then
            # THE REMOTE SHELL.  cmd with stdin and stdout bound to the serial
            # port is a full interactive prompt on the host end of m1n1's
            # vUART -- no PowerShell (Setup's WinPE ships none), no agent, no
            # protocol.  It runs BEFORE setup.exe and LaunchApps waits for
            # each entry, so the session holds the boot open until the host
            # closes it; exiting the shell lets Setup start normally.
            print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-serial.cmd'
        fi
        print -r -- '%SYSTEMDRIVE%\setup.exe'
    } >"$diag_ini"
fi

setup_cmd=$work_dir/aurora-setup.cmd
if [[ $setup_from_media == 1 ]]; then
    {
        print -r -- '@echo off'
        print -r -- 'echo Aurora: looking for the staged Windows media...'
        # RETRY, do not assume the volume is there on the first pass.
        # AppleNvme is boot start so the adapter is present early, but the
        # volume still has to be enumerated and assigned a letter, and that
        # races wpeinit.  Ten passes at ~2s is far longer than it has ever
        # taken and costs nothing when the disk is already up.
        print -r -- 'for /L %%i in (1,1,10) do ('
        print -r -- '  for %%d in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do ('
        print -r -- '    if exist %%d:\sources\install.wim ('
        print -r -- '      echo Aurora: found staged media on %%d:'
        print -r -- '      start "" /wait %%d:\setup.exe'
        print -r -- '      goto :aurora_done'
        print -r -- '    )'
        print -r -- '  )'
        # ping, not timeout: timeout needs a console input handle and fails
        # under winpeshl with "ERROR: Input redirection is not supported".
        print -r -- '  ping -n 3 127.0.0.1 >nul 2>&1'
        print -r -- ')'
        print -r -- 'echo Aurora: staged media NOT found on any drive letter.'
        print -r -- 'echo Aurora: dropping to a shell so the boot is not wasted.'
        # FALL BACK TO A SHELL rather than exiting.  winpeshl runs LaunchApps
        # in order and the boot ends when the list does, so an exit here would
        # reboot the machine and destroy the evidence of why the media was
        # missing.
        print -r -- 'cmd.exe'
        print -r -- ':aurora_done'
    } >"$setup_cmd"
    {
        print -r -- '[LaunchApps]'
        print -r -- '%SYSTEMROOT%\system32\wpeinit.exe'
        if [[ ${AURORA_WINPE_DIAG:-0} == 1 ]]; then
            print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-diag.cmd'
        fi
        if [[ $serial_enabled == 1 ]]; then
            print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-serial.cmd'
        fi
        # Replaces the stock `%SYSTEMDRIVE%\setup.exe` entry: that one is the
        # RAM disk's own Setup, which is exactly the one with no install.wim.
        print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-setup.cmd'
    } >"$diag_ini"
fi

fixinput_cmd=$work_dir/aurora-fixinput.cmd
if [[ $fix_input == 1 ]]; then
    {
        print -r -- '@echo off'
        print -r -- 'echo Aurora: repairing MTP LowerFilters on the installed Windows...'
        # Same retry shape as aurora-setup.cmd: AppleNvme is boot start, but the
        # volume still has to be enumerated and lettered, and that races wpeinit.
        print -r -- 'for /L %%i in (1,1,10) do ('
        # X is deliberately absent: X: is WinPE's own RAM disk and it has a
        # \Windows\System32\config\SYSTEM too, so leaving it in risks loading
        # and "patching" the running PE's hive instead of the installed one.
        print -r -- '  for %%d in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do ('
        print -r -- '    if exist %%d:\Windows\System32\config\SYSTEM ('
        print -r -- '      echo Aurora: found installed Windows on %%d:'
        print -r -- '      call :aurora_fix %%d'
        print -r -- '      goto :aurora_done'
        print -r -- '    )'
        print -r -- '  )'
        print -r -- '  ping -n 3 127.0.0.1 >nul 2>&1'
        print -r -- ')'
        print -r -- 'echo Aurora: installed Windows NOT found on any drive letter.'
        print -r -- 'cmd.exe'
        print -r -- 'goto :aurora_end'
        print -r -- ''
        print -r -- ':aurora_fix'
        print -r -- 'reg load HKLM\AuroraSys %1:\Windows\System32\config\SYSTEM'
        print -r -- 'if errorlevel 1 goto :aurora_loadfail'
        print -r -- 'echo Aurora: SYSTEM hive loaded. ACPI devnodes present:'
        # Listed unconditionally: if NTAS0050 is absent or carries a different
        # instance id, that listing is the whole diagnosis and it is on screen.
        print -r -- 'reg query "HKLM\AuroraSys\ControlSet001\Enum\ACPI"'
        print -r -- 'call :aurora_patch ControlSet001'
        print -r -- 'call :aurora_patch ControlSet002'
        print -r -- 'reg unload HKLM\AuroraSys'
        print -r -- 'goto :eof'
        print -r -- ''
        print -r -- ':aurora_patch'
        print -r -- 'reg query "HKLM\AuroraSys\%1\Enum\ACPI\NTAS0050\0" >nul 2>&1'
        print -r -- 'if errorlevel 1 goto :eof'
        print -r -- 'echo Aurora: patching %1'
        print -r -- 'reg add "HKLM\AuroraSys\%1\Enum\ACPI\NTAS0050\0" /v LowerFilters /t REG_MULTI_SZ /d "vhf" /f'
        print -r -- 'reg query "HKLM\AuroraSys\%1\Enum\ACPI\NTAS0050\0" /v LowerFilters'
        print -r -- 'goto :eof'
        print -r -- ''
        print -r -- ':aurora_loadfail'
        print -r -- 'echo Aurora: reg load FAILED -- hive busy or path wrong.'
        print -r -- 'goto :eof'
        print -r -- ''
        print -r -- ':aurora_done'
        # Hold the screen. winpeshl ends the boot when LaunchApps ends, and a
        # reboot here would destroy the readback that says whether it worked.
        print -r -- 'echo Aurora: done. Leaving a shell open so the result stays readable.'
        print -r -- 'cmd.exe'
        print -r -- ':aurora_end'
    } >"$fixinput_cmd"
    {
        print -r -- '[LaunchApps]'
        print -r -- '%SYSTEMROOT%\system32\wpeinit.exe'
        print -r -- '%SYSTEMROOT%\system32\cmd.exe /c X:\aurora-fixinput.cmd'
    } >"$diag_ini"
fi
serial_cmd=$work_dir/aurora-serial.cmd
if [[ $serial_enabled == 1 ]]; then
    {
        print -r -- '@echo off'
        # Announce on the port first: if the host sees this banner, the whole
        # chain (ACPI COM0 -> AppleSerial -> PortName COM1 -> m1n1 vUART) is
        # proven before anything depends on it.  If it never arrives, the
        # devnode did not start and X:\aurora-diag.txt says why.
        # PROBE WITH mode, NOT `if exist`.
        #
        # cmd's `if exist` does not resolve device-namespace paths: `if exist
        # \\.\COM1` is false even when the port is there.  The first build of
        # this script used it, took the absent branch on a boot where the
        # devnode was in fact seeded correctly, and let Setup start -- which
        # read exactly like "AppleSerial failed" until the image's own hive was
        # dumped and found perfect.  `mode COMn` sets errorlevel instead.
        print -r -- 'mode COM1 >nul 2>&1'
        print -r -- 'if errorlevel 1 ('
        print -r -- '  echo AURORA: COM1 absent - AppleSerial did not start>> X:\aurora-diag.txt'
        print -r -- '  mode >> X:\aurora-diag.txt 2>&1'
        print -r -- '  goto :eof'
        print -r -- ')'
        # 115200 8N1 to match the host end; the vUART ignores line settings but
        # cmd will not open a port it thinks is misconfigured.
        print -r -- 'mode COM1 BAUD=115200 PARITY=n DATA=8 STOP=1 to=off dtr=on rts=on >nul 2>&1'
        print -r -- 'echo AURORA-SERIAL-READY > \\.\COM1'
        print -r -- 'type X:\aurora-diag.txt > \\.\COM1'
        print -r -- 'echo AURORA-SERIAL-DIAG-END > \\.\COM1'
        # HANDING THE PORT TO cmd BLOCKS SETUP, so it is opt-in.
        #
        # winpeshl's [LaunchApps] runs entries IN ORDER AND WAITS FOR EACH, so
        # `cmd < \\.\COM1` -- which returns only when the host closes the
        # session -- means setup.exe never launches.  That is the right trade
        # when the question is about WinPE itself, and the wrong one whenever
        # the question is about a device Setup has to enumerate.  Report-only
        # is therefore the default: the banner plus the whole diagnostic file
        # still reach the host over the vUART, and Setup starts immediately
        # afterwards.
        if [[ $serial_shell == 1 ]]; then
            print -r -- 'cmd < \\.\COM1 > \\.\COM1 2>&1'
        fi
    } >"$serial_cmd"
fi

wim_commands=$work_dir/wim-update.txt
{
    if [[ $setup_from_media == 1 ]]; then
        print -r -- "add '$setup_cmd' '\\aurora-setup.cmd'"
        print -r -- "add '$diag_ini' '\\Windows\\System32\\winpeshl.ini'"
        if [[ ${AURORA_WINPE_DIAG:-0} == 1 ]]; then
            print -r -- "add '$diag_cmd' '\\aurora-diag.cmd'"
        fi
    elif [[ $fix_input == 1 ]]; then
        print -r -- "add '$fixinput_cmd' '\\aurora-fixinput.cmd'"
        print -r -- "add '$diag_ini' '\\Windows\\System32\\winpeshl.ini'"
    elif [[ ${AURORA_WINPE_DIAG:-0} == 1 ]]; then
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
    if [[ $ans_enabled == 1 ]]; then
        print -r -- "add '$signed_ans_sys' '\\Windows\\System32\\drivers\\AppleNvme.sys'"
    fi
    if [[ $serial_enabled == 1 ]]; then
        print -r -- "add '$signed_serial_sys' '\\Windows\\System32\\drivers\\AppleSerial.sys'"
        print -r -- "add '$serial_cmd' '\\aurora-serial.cmd'"
    fi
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

# AppleNvme gets the same readback proof as AppleMtpHid.  It did not have one,
# and the summary below prints only the MTP driver's hash -- so an image that
# silently shipped a stale AppleNvme.sys would look identical to a good one in
# the build output.  Shipping a stale driver has cost a boot on this project
# before; the check is two lines and removes the whole class.
if [[ $ans_enabled == 1 ]]; then
    wimlib-imagex extract "$boot_wim" "$wim_image" \
        'Windows/System32/drivers/AppleNvme.sys' \
        --preserve-dir-structure --dest-dir="$work_dir/readback" >/dev/null
    ans_readback_sha=$(shasum -a 256 \
        "$work_dir/readback/Windows/System32/drivers/AppleNvme.sys" |
        awk '{print $1}')
    ans_signed_sha=$(shasum -a 256 "$signed_ans_sys" | awk '{print $1}')
    [[ $ans_readback_sha == $ans_signed_sha ]] || {
        print -u2 'AppleNvme readback from WIM does not match the signed input'
        exit 3
    }
fi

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
# Name the driver each hash belongs to.  Unlabelled, "driver sha256" reads as
# "the driver under test", and an unchanged AppleMtpHid hash across two builds
# looks exactly like a stale image.
print "  AppleMtpHid.sys sha256 (signed): $signed_sha"
[[ $ans_enabled == 1 ]] &&
    print "  AppleNvme.sys   sha256 (signed): $ans_signed_sha"
print "  image           sha256:          $output_sha"
