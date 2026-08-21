#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Host tests for the J414s SD host controller miniport.
#
# No hardware is touched: no m1n1 proxy connection, no /dev/cu.usbmodem*, no
# PCI access.  The GL9755's sub-word read defect is REPRODUCED in a simulated
# controller so the fix is proven rather than asserted.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
driver_dir="$(dirname "$here")"

core_out="$(mktemp -d "${TMPDIR:-/tmp}/apple-sdhost-tests.XXXXXX")"
trap 'rm -rf "$core_out"' EXIT HUP INT TERM

build_and_run_core() {
    local compiler="$1"
    local name="$2"
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$driver_dir/AppleSdHostCore.c" "$here/AppleSdHostCoreTests.c" \
        -o "$core_out/$name"
    "$core_out/$name"
}

build_and_run_core "${CC:-cc}" sdhost-core
if command -v clang >/dev/null 2>&1; then
    build_and_run_core clang sdhost-core-sanitize -fsanitize=address,undefined
else
    echo "apple-sdhost: SKIP sanitizer pass (no clang)"
fi

"$here/run-dart-core-tests.sh"

# PnP cleanup must wait only for this driver's poll DPC.  A global DPC flush
# can block an SD restart behind an unrelated high-rate device indefinitely.
if rg -q 'KeFlushQueuedDpcs[[:space:]]*\(' "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost cleanup globally flushes DPCs" >&2
    exit 1
fi
for api in ExInitializeRundownProtection ExAcquireRundownProtection \
           ExReleaseRundownProtection ExWaitForRundownProtectionRelease; do
    if ! rg -q "$api" "$driver_dir/AppleSdHost.c"; then
        echo "FAIL: AppleSdHost poll rundown is missing $api" >&2
        exit 1
    fi
done
for path in AppleSdHostQueueTelemetry AppleSdHostPollRoutine AppleSdHostRequestDpc; do
    if ! rg -Uq "(?s)static VOID $path.*ExAcquireRundownProtection.*ExReleaseRundownProtection" \
        "$driver_dir/AppleSdHost.c"; then
        echo "FAIL: $path is not protected by per-slot rundown" >&2
        exit 1
    fi
done
echo "AppleSdHost: DPC and telemetry paths use per-slot rundown"

# Driver Type B is advertised and therefore must be accepted. It is the SD
# default and needs no register write, but refusing it makes sdport's child
# fail START after card enumeration.
if ! rg -Uq '(?s)case SdSetDriverType:.*SdDriverTypeB.*STATUS_SUCCESS' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost advertises Driver Type B but does not accept it" >&2
    exit 1
fi
echo "AppleSdHost: advertised Driver Type B is accepted"

# SdResetHw carries no ResetType payload and SDPORT ignores its return value.
# It must neither consume the undefined union nor destroy configured host state.
if ! rg -Uq '(?s)case SdResetHw:.*status = STATUS_SUCCESS;.*case SdResetHost:.*Parameters\.ResetType' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost treats advisory SdResetHw as a destructive reset" >&2
    exit 1
fi
echo "AppleSdHost: advisory hardware reset preserves configured host state"

# A hot-reloaded miniport can inherit a physically powered card from its old
# instance. Merely writing POWER_CONTROL=0 and immediately restoring it does
# not meet the SD power-cycle discharge interval.
if ! rg -Uq '(?s)AppleSdHostWritePowerControl\(Slot, 0u\);.*ntasi_sdhost_stall\(&Slot->Bus, 2000u\);.*sequence\.main_rail' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost power cycle does not hold the card rail off" >&2
    exit 1
fi
echo "AppleSdHost: restart power cycle includes the SD discharge interval"

# Upstream GL9755 probe toggles PCI D3hot -> D0. The two 10 ms waits are the
# mandatory PCI PM transition delays; without this reset, an SDHCI-only hot
# restart leaves the card-side state wedged.
if ! rg -Uq '(?s)AppleSdHostResetPciFunction.*APPLE_SDHOST_PCI_PM_D3HOT.*SdPortWait\(10000u\);.*APPLE_SDHOST_PCI_PM_STATE_MASK.*SdPortWait\(10000u\);' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost is missing the GL9755 PCI PM reset sequence" >&2
    exit 1
fi
echo "AppleSdHost: GL9755 probe performs the guarded PCI PM reset"

# GL9755 reports WRITE_PROTECT low before SDPORT powers the card.  SDPORT
# treats TRUE as sticky for the card session, so the callback must not consume
# that physically invalid early sample.  It will be called again after power.
if ! rg -Uq '(?s)AppleSdHostGetWriteProtectState.*writeProtected = FALSE;.*CurrentPowerControl != 0u.*NTASI_SDHOST_STATE_WRITE_PROTECT' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost caches GL9755 write protect before card power" >&2
    exit 1
fi
echo "AppleSdHost: write-protect sampling waits for powered hardware"

# SDPORT owns its intrusive request queues during its Cleanup callback. The
# miniport must quiesce its private paths without completing the port-owned
# request a second time; that double removal fast-fails in sdport.sys.
if ! rg -Uq '(?s)static VOID AppleSdHostCleanup.*slot->Stopping = TRUE;.*slot->CurrentRequest = NULL;.*ExWaitForRundownProtectionRelease' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost cleanup does not quiesce its private request path" >&2
    exit 1
fi
if rg -Uq '(?s)static VOID AppleSdHostCleanup.*SdPortCompleteRequest' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost cleanup completes an SDPORT-owned request" >&2
    exit 1
fi
echo "AppleSdHost: cleanup leaves intrusive request teardown to SDPORT"

if ! rg -Uq '(?s)IRP_MN_REMOVE_DEVICE.*IoCallDriver.*IoReleaseRemoveLockAndWait.*IoDetachDevice.*IoDeleteDevice' \
    "$driver_dir/AppleSdHostFilter.c"; then
    echo "FAIL: AppleSdHostFilter does not forward, drain, detach and delete in order" >&2
    exit 1
fi
if ! rg -Uq '(?s)AppleSdHostFilterForwardLocked.*IoSetCompletionRoutine.*AppleSdHostFilterForwardCompletion' \
    "$driver_dir/AppleSdHostFilter.c" ||
   ! rg -Uq '(?s)AppleSdHostFilterForwardCompletion.*IoReleaseRemoveLock' \
    "$driver_dir/AppleSdHostFilter.c"; then
    echo "FAIL: AppleSdHostFilter releases asynchronous IRPs before completion" >&2
    exit 1
fi
if ! rg -Uq 'AppleSdHostFilter_CopyFiles = 12' "$driver_dir/AppleSdHost.inx" ||
   ! rg -Fq 'ServiceBinary = %12%\AppleSdHostFilter.sys' "$driver_dir/AppleSdHost.inx"; then
    echo "FAIL: AppleSdHostFilter does not use a stable service image path" >&2
    exit 1
fi
echo "AppleSdHost: resource filter drains asynchronous IRPs before unload"
echo "AppleSdHost: resource filter unload and stable-image contracts hold"

if ! rg -Uq '(?s)TelemetryStopping.*AppleSdHostQueueTelemetry.*TelemetryStopping.*ExAcquireRundownProtection' \
    "$driver_dir/AppleSdHost.c" ||
   ! rg -Uq '(?s)TelemetryStopping, 1.*ExWaitForRundownProtectionRelease.*IoFreeWorkItem' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: telemetry work can outlive SD miniport cleanup" >&2
    exit 1
fi
echo "AppleSdHost: telemetry work is closed and drained on cleanup"

# DMA is only ever advertised behind DART bypass.  Before bypass existed this
# was "never advertise DMA"; the invariant that actually mattered was always
# the gate, so it is now stated as the gate.  If DmaEnabled could be set
# without DartBypassEnabled, the controller would DMA through a stream with no
# translation for those addresses and every data command would fault.
if ! rg -Uq '(?s)slot->DmaEnabled = \(slot->DartBypassEnabled &&.*slot->Caps\.adma2 &&.*slot->Caps\.address_64bit\)' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost enables DMA without proving dart-apcie1 bypass" >&2
    exit 1
fi
# And the capability block still has a fully PIO branch for when it is not.
if ! rg -Uq '(?s)if \(slot->DmaEnabled\).*ScatterGatherDma = 1u;.*Address64Bit = 1u;.*\} else \{.*DmaDescriptorSize = 0u;.*PioTransferMaxThreshold = MAXULONG;.*ScatterGatherDma = 0u;.*Address64Bit = 0u' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost has no PIO-only path when dart-apcie1 is not in bypass" >&2
    exit 1
fi
echo "AppleSdHost: DMA is advertised only behind proven dart-apcie1 bypass"

if ! rg -Uq '(?s)AppleSdHostProbeDart.*MmMapIoSpaceEx.*PAGE_READONLY.*ntasi_sd_dart_probe.*MmUnmapIoSpace' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost DART capability probe is not transient and read-only" >&2
    exit 1
fi
# The inventory probe must still come first, and the only writer must refuse to
# touch a stream whose read-only probe did not succeed.
if ! rg -Uq '(?s)AppleSdHostProbeDart\(slot\);.*AppleSdHostEnableDartBypass\(slot' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost writes DART state before its hardware probe" >&2
    exit 1
fi
if ! rg -Uq '(?s)static VOID AppleSdHostEnableDartBypass.*Slot->DartProbeStatus != NTASI_SD_DART_OK.*return;.*PARAMS4_FULL_BYPASS.*return;.*AppleSdHostSetBusMaster\(Miniport, FALSE.*ntasi_sd_dart_enable_bypass' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost DART bypass is not fail-closed behind probe and bus master" >&2
    exit 1
fi
# Bus mastering must come back on, and the stream must be taken out of bypass
# before the device can be handed to anything else.
if ! rg -Uq '(?s)ntasi_sd_dart_enable_bypass.*AppleSdHostSetBusMaster\(Miniport, TRUE' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost leaves PCI bus mastering disabled after the DART transition" >&2
    exit 1
fi
if ! rg -Uq '(?s)ExWaitForRundownProtectionRelease.*AppleSdHostDisableDartBypass' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost leaves dart-apcie1 in bypass after cleanup" >&2
    exit 1
fi
echo "AppleSdHost: DART bypass is probe-gated, bus-master-safe and undone on cleanup"

# High Speed is a vendor PLL transition, not an SDHCI divider.  The SDHCI
# enable bit must never be set unless that transition was performed and read
# back, or the card is told to clock faster than the host does.
if ! rg -Uq '(?s)Supported\.HighSpeed =.*slot->HighSpeedEnabled && slot->Caps\.high_speed' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost advertises High Speed without its PLL transition" >&2
    exit 1
fi
if ! rg -Uq '(?s)case SdBusSpeedSDR25:.*!Slot->Caps\.high_speed \|\| !Slot->HighSpeedEnabled.*STATUS_NOT_SUPPORTED' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost sets High Speed Enable without its PLL transition" >&2
    exit 1
fi
# The vendor write protect must be re-locked on every exit, including failures.
if ! rg -Uq '(?s)static VOID AppleSdHostProgramHighSpeedPll.*GLI_WRITE_PROTECT,.*plan\.write_protect_unlocked.*readback == plan\.pll_final.*GLI_WRITE_PROTECT,.*plan\.write_protect_locked' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost can leave the GL9755 vendor write protect unlocked" >&2
    exit 1
fi
echo "AppleSdHost: High Speed is gated on a read-back PLL transition"

# SDPORT does not carry a built-in allowlist for client-issued commands. It
# reads the two tables from the active host miniport's service Parameters key.
# Omitting them lets card enumeration finish but makes SDSTOR child START fail
# with STATUS_ACCESS_DENIED before its first command reaches this miniport.
if ! rg -Uq '(?s)"SdCmdFlags",1,.*0A,19.*25,01' "$driver_dir/AppleSdHost.inx" ||
   ! rg -Uq '(?s)"SdAppCmdFlags",1,.*06,01.*33,01' "$driver_dir/AppleSdHost.inx"; then
    echo "FAIL: AppleSdHost does not publish SDPORT command authorization tables" >&2
    exit 1
fi
echo "AppleSdHost: SDPORT command authorization tables are installed"

# STATUS_MORE_PROCESSING_REQUIRED is SDPORT's normal handshake for another PIO
# block, despite carrying the NT failure severity bit. It must not erase the
# last genuine transfer failure in telemetry.
if ! rg -Uq '(?s)!NT_SUCCESS\(Result\).*Result != STATUS_MORE_PROCESSING_REQUIRED' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost records the normal PIO continuation as a failure" >&2
    exit 1
fi
echo "AppleSdHost: PIO continuation does not overwrite failure telemetry"

# The target's periodic timer resolves to about 15.6 ms even when configured
# for 1 ms. PIO must get an immediate bounded poll, and multi-block transfers
# must remain enabled so throughput is not intentionally limited to CMD17.
if ! rg -Uq '(?s)KeSetTimerEx.*KeInsertQueueDpc\(&Slot->PollKickDpc.*APPLE_SDHOST_FAST_POLL_COUNT.*SdPortWait\(APPLE_SDHOST_FAST_POLL_US\)' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost PIO still depends on the periodic timer cadence" >&2
    exit 1
fi
if ! rg -q 'MaximumBlockCount = 0xFFFFu' "$driver_dir/AppleSdHost.c" ||
   ! rg -q 'Supported\.AutoCmd12 = 1' "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost does not advertise multi-block PIO" >&2
    exit 1
fi
echo "AppleSdHost: immediate bounded polling preserves multi-block PIO"

# ARM64 register-buffer accessors advance the register pointer too. The SDHCI
# data port is one fixed FIFO address, so every call must transfer one dword.
if rg -U -q 'SdPort(Read|Write)RegisterBufferUlong\([^;]*,\s*words\s*\)' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost PIO walks past the fixed SDHCI data port" >&2
    exit 1
fi
if [ "$(rg -c '&wordBuffer\[index\], 1u\)' "$driver_dir/AppleSdHost.c")" -ne 2 ]; then
    echo "FAIL: AppleSdHost PIO does not access the fixed FIFO one dword at a time" >&2
    exit 1
fi
echo "AppleSdHost: PIO keeps every dword access on the fixed data port"

# The access-width contract against the built ARM64 image, when one exists.
# This is the check that cannot be satisfied by source-level convention alone.
image="${APPLE_SDHOST_IMAGE:-$(dirname "$driver_dir")/../build/apple-sdhost/AppleSdHost.sys}"
if [[ -f "$image" ]]; then
    python3 "$driver_dir/check-access-width.py" "$image"

    # Negative test: the checker must reject an image that reads sub-word.  A
    # gate that has never been observed to fail is not a gate.  Corrupting the
    # import name in a copy makes the checker see a call site it does not
    # expect, which is the same shape of failure a real regression produces.
    probe="$core_out/mutated.sys"
    python3 - "$image" "$probe" <<'PY'
import sys
data = bytearray(open(sys.argv[1], "rb").read())
# Rename the dword reader's import to the halfword reader's, so the image
# appears to call SdPortReadRegisterUshort from every dword read site.
old = b"SdPortReadRegisterUlong\x00"
new = b"SdPortReadRegisterUshort"
index = data.find(old)
if index < 0:
    raise SystemExit("could not find the import name to mutate")
data[index:index + len(new)] = new
open(sys.argv[2], "wb").write(bytes(data))
PY
    if python3 "$driver_dir/check-access-width.py" "$probe" >/dev/null 2>&1; then
        echo "FAIL: check-access-width.py accepted an image with extra sub-word reads" >&2
        exit 1
    fi
    echo "apple-sdhost: access-width checker rejects a sub-word regression"
else
    echo "apple-sdhost: SKIP image check (build with drivers/AppleSdHost/build-macos.sh)"
fi

echo "AppleSdHost host tests: PASS"
