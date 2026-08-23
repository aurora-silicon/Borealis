#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Immutable-package verification for the J414s SD card reader start filter
# (AppleSdhc, PCI\VEN_17A0&DEV_9755) staged by
# tools/build-apple-sdhc-filter-macos.sh.  Modeled on
# tools/verify-apple-kbd-backlight-package.sh.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
stage=${1:-$project_dir/build/apple-sdhc-filter-stage}
manifest=$stage/SHA256SUMS.txt
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}

for required in "$manifest" \
    "$stage/package/AppleSdhc.inf" "$stage/package/AppleSdhc.sys" \
    "$stage/package/AppleSdhc.cat"; do
    [[ -f $required ]] || {
        print -u2 "missing immutable SD filter package input: $required"
        exit 2
    }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
[[ -x $readobj ]] || { print -u2 "missing llvm-readobj: $readobj"; exit 2; }
if find "$stage" -type f -iname '*.pfx' -print -quit | grep -q .; then
    print -u2 'refusing an SD filter stage containing a private-key PFX'
    exit 3
fi

(cd "$stage" && shasum -a 256 -c SHA256SUMS.txt >/dev/null)
for member in package/AppleSdhc.inf package/AppleSdhc.sys \
    package/AppleSdhc.cat; do
    grep -Eq "^[[:xdigit:]]{64}  ./$member$" "$manifest" || {
        print -u2 "SHA256SUMS.txt does not pin $member"
        exit 3
    }
done

inf=$stage/package/AppleSdhc.inf
grep -Eiq '^[[:space:]]*CatalogFile[[:space:]]*=[[:space:]]*AppleSdhc\.cat[[:space:]]*$' "$inf" || {
    print -u2 "$inf does not name AppleSdhc.cat"; exit 3
}
# A stale DriverVer makes dism silently keep an older package on an offline
# image, so the exact stamp is part of the contract, not a nicety.
expected_driver_ver=${NTASI_SDHC_DRIVER_VER:-08/06/2026,0.10.0.0}
grep -Fxq "DriverVer = $expected_driver_ver" "$inf" || {
    print -u2 "$inf does not carry DriverVer $expected_driver_ver"; exit 3
}

# Binding must stay narrow.  Exactly one [Models] entry, and it must be the
# exact hardware ID: a compatible-ID (PCI\CC_0805xx) or ACPI\PNP0D40 entry
# would put this filter above SD host controllers it was never reasoned
# about.  Comments are stripped first -- the INX legitimately discusses
# PCI\CC_080501 in prose.
models_body=$(awk '
    /^\[Models\./ { active = 1; next }
    /^\[/ && active { exit }
    active { sub(/;.*/, ""); if (NF) print }
' "$inf")
model_lines=$(print -r -- "$models_body" | grep -c . || true)
[[ $model_lines == 1 ]] || {
    print -u2 -r -- "$inf matches $model_lines devices; exactly one is required"
    exit 3
}
print -r -- "$models_body" | grep -Eq \
    '=[[:space:]]*AppleSdhc_Install,[[:space:]]*PCI\\VEN_17A0&DEV_9755[[:space:]]*$' || {
    print -u2 -r -- "$inf does not bind exactly PCI\\VEN_17A0&DEV_9755"
    print -u2 -r -- "$models_body"
    exit 3
}

# The filter must be layered, never substituted for sdbus: sdbus.inf's own
# sections have to be pulled in, and the filter service must be registered as
# an UpperFilters entry rather than as the associated (function) service.
# MSISupported is not optional and not a nicety.  Installing this package
# re-ranks the devnode, PnP reinstalls it, and the reinstall rewrites Device
# Parameters -- where the ONLY copy of MSISupported=1 for VEN_17A0 lived, as a
# hand-written offline edit (build/m2-pro-readiness/deploy-results-048/
# enable-msi.txt).  Without it pci.sys emits a line-based-only requirement that
# no _PRT can satisfy: code 12 CM_PROB_NORMAL_CONFLICT, which then outlives the
# uninstall because nothing re-writes the value.  The INF must carry it.
for needed in 'Include = sdbus.inf' 'Needs = SDHost' 'Needs = SDHost.Services' \
    'HKR,,"UpperFilters",0x00010000,"AppleSdhc"' \
    '"MSISupported",0x00010001,1' \
    '"MessageNumberLimit",0x00010001,1'; do
    grep -Fq "$needed" "$inf" || {
        print -u2 "$inf is missing: $needed"; exit 3
    }
done

# 0.7.0.0.  NO CLASS-LEVEL UpperFilters.  0.6.0.0 added one as a second,
# HKR-free registration path because the per-devnode AddReg had silently failed
# to land.  The AddReg is now confirmed working on hardware, and 0.6.0.0's
# start path -- the first this filter ever executed -- stalled CPU 0 hard
# enough to stop the machine booting four times running
# ("HV: Failed to rendezvous, missing CPUs: 0x1", sdbus StartPending).  A
# driver with that history does not get loaded into every SDHost-class device's
# stack for a registration path it no longer needs.
#
# Comments are stripped first: the INX explains at length why the entry is
# gone, and naming the class key in prose is not the same as writing it.
if awk '{ sub(/;.*/, ""); print }' "$inf" |
        grep -Eq 'HKLM,"?SYSTEM\\CurrentControlSet\\Control\\Class'; then
    print -u2 "$inf writes a CLASS-level registry value.  0.7.0.0 removed the"
    print -u2 "class UpperFilters entry: the per-devnode AddReg is confirmed"
    print -u2 "working, and this driver's start path has stalled a CPU before."
    exit 3
fi

# The .HW section must carry no Include/Needs.  MSISupported, written by that
# same section into a SUBKEY, landed; UpperFilters, written at the ROOT of the
# same HKR in a section that also carried `Needs = SDHost.HW`, did not.  The
# Needs directive is one of exactly two candidate explanations and it buys one
# value (UINumberDescFormat), which this package now writes itself.
hardware_body=$(awk '
    $0 == "[AppleSdhc_Install.NT.HW]" { active = 1; next }
    /^\[/ && active { exit }
    active { sub(/;.*/, ""); if (NF) print }
' "$inf")
if print -r -- "$hardware_body" | grep -Eiq '^[[:space:]]*(Needs|Include)[[:space:]]*='; then
    print -u2 "[AppleSdhc_Install.NT.HW] still carries Include/Needs; the"
    print -u2 "UpperFilters AddReg in that section has already failed to land"
    print -u2 "once with those present."
    exit 3
fi
grep -Fq 'HKR,,"UINumberDescFormat",,%SDBUSSlot%' "$inf" || {
    print -u2 "$inf drops sdbus.inf's [SDHost.HW] UINumberDescFormat value"
    exit 3
}

# Install-time breadcrumbs.  Without these, "the driver never loaded" and "the
# INF section never ran" write the same nothing, which is exactly the ambiguity
# that cost a hardware cycle on 2026-08-01.
# DERIVED from expected_driver_ver, not hardcoded.  Three literal copies of the
# revision lived here and all three went stale when the INX moved 0.8 -> 0.9 ->
# 0.10, so the verifier failed the package for carrying the CORRECT value.  The
# encoding is the one AppleSdhcTelemetry.h uses: major << 24 | minor << 16.
expected_revision=$(python3 -c '
import sys
parts = [int(p) for p in sys.argv[1].split(",")[1].split(".")]
while len(parts) < 4:
    parts.append(0)
print("0x%08X" % ((parts[0] << 24) | (parts[1] << 16)))' "$expected_driver_ver")
for breadcrumb in \
    "HKR,,\"NtasiSdhcInstallSection\",0x00010001,$expected_revision" \
    "HKR,,\"NtasiSdhcHwSection\",0x00010001,$expected_revision" \
    "HKLM,\"SOFTWARE\\NTASP\\AppleSdhc\",\"PackageVersion\",0x00010001,$expected_revision"; do
    grep -Fq "$breadcrumb" "$inf" || {
        print -u2 "$inf is missing the install breadcrumb: $breadcrumb"; exit 3
    }
done
# 2026-08-01, THIRD revision of this gate, and the last one that will be made
# without a live capture to justify it.  It required DevicePolicy 2, then
# required 3; it now requires NEITHER, because both were measured on hardware
# and both produced the same regression:
#
#   no package installed        -> code 10 CM_PROB_FAILED_START 0xC0000001
#   package + DevicePolicy = 2  -> code 12 CM_PROB_NORMAL_CONFLICT
#   package + DevicePolicy = 3  -> code 12 CM_PROB_NORMAL_CONFLICT
#
# A hypothesis that predicts the same outcome for both values of its own
# variable is not about that variable.  What settles it is the single capture in
# which this devnode ever reached problem=0 --
# build/m2-pro-readiness/logs/boot-msilimit.log:1176-1184 -- taken with NO
# policy set at all (`affinity_policy: 0  targeted_processors: 0`):
#
#   translated = 020103000b000000000b00000002000000000000
#                                            ^^^^^^^^ Affinity = 0x200
#
# One bit, CPU 9, out of an active 0x3ff.  The arbiter's default here is already
# a single-processor grant, so every DevicePolicy this package ever asked for
# was a request for something it was going to be given anyway -- while adding a
# devnode registry write, and a devnode reinstall, to a boot whose MSI grant is
# order-dependent against a shared 32-line bank.  Ask for nothing.
#
# The 0xA0 INTERNAL_POWER_ERROR is not the reason to keep it either: that
# bugcheck's root cause is fixed in the HAL extension.  AppleAicSetLineState no
# longer returns STATUS_NOT_SUPPORTED into KiIntSteerSetDestination; it admits
# InterruptPolarityUnknown (the polarity the HAL's own reconstructed state
# carries) and counts anything genuinely inexpressible in
# gNtasiLineStateRejectCount.  The runtime narrowing in AppleSdhc.sys is
# unchanged and still runs.
# Comments are stripped first, exactly as the [Models] check above does: the
# INX explains at length WHY it no longer sets an affinity policy, and naming
# the key in prose is not the same as setting it.  Without this the gate fired
# on its own rationale -- 2 matches in the built INF, both comments, zero
# directives.
if awk '{ sub(/;.*/, ""); print }' "$inf" |
        grep -Fq 'Interrupt Management\Affinity Policy'; then
    print -u2 "$inf sets an interrupt affinity policy; both values of it have"
    print -u2 "been measured and both produced code 12.  Ask for nothing."
    exit 3
fi
grep -Eq '^AddService = AppleSdhc, *, *AppleSdhc_Service$' "$inf" || {
    print -u2 "$inf does not add AppleSdhc as a flagless (filter) service"
    exit 3
}

service_body=$(awk '
    $0 == "[AppleSdhc_Service]" { active = 1; next }
    /^\[/ && active { exit }
    active { print }
' "$inf")
print -r -- "$service_body" | grep -Eiq '^[[:space:]]*StartType[[:space:]]*=[[:space:]]*3[[:space:]]*$' || {
    print -u2 'AppleSdhc_Service is not demand-start (StartType=3)'; exit 3
}
# ErrorControl normal: a filter that fails to load must not take the boot
# with it -- the inbox stack it is layered over has to keep running.
print -r -- "$service_body" | grep -Eiq '^[[:space:]]*ErrorControl[[:space:]]*=[[:space:]]*1[[:space:]]*$' || {
    print -u2 'AppleSdhc_Service is not ErrorControl=1 (normal, boot continues)'
    exit 3
}

sys=$stage/package/AppleSdhc.sys
headers=$("$readobj" --file-headers --coff-imports "$sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 "$sys is not ARM64"; exit 3
}
[[ $headers == *'Name: ntoskrnl.exe'* ]] || {
    print -u2 "$sys does not import ntoskrnl.exe"; exit 3
}
# WDM by construction: the INX registers no KMDF binding, so a WDFLDR import
# would mean an image WdfLdr can never bind (tests/test_kmdf_inf_binding.py).
[[ $headers != *'Name: WDFLDR.SYS'* ]] || {
    print -u2 "$sys imports WDFLDR.SYS but the INF registers no KmdfService"
    exit 3
}

verify_output=$($signer verify -catalog "$stage/package/AppleSdhc.cat" -in "$sys" 2>&1 || true)
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)'
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $stage/package/AppleSdhc.cat"
current_digest=$(print -r -- "$verify_output" | awk '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'AppleSdhc.cat member digest mismatch'; exit 4
}
verify_output=$($signer verify -in "$sys" 2>&1 || true)
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM Test Cert 2017 (TEST ONLY)' || {
    print -u2 "$sys lacks an embedded OEM test signature"; exit 4
}

print 'Apple SD host controller filter immutable package: PASS'
shasum -a 256 "$inf" "$sys" "$stage/package/AppleSdhc.cat"
