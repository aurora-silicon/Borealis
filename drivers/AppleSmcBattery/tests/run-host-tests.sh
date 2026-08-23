#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-smc-battery-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" smc-battery-core AppleSmcBatteryCoreTests.c \
    "$root/AppleSmcBatteryCore.c"
build_and_run "$compiler" smc-battery-plan AppleSmcBatteryPlanTests.c \
    "$root/AppleSmcBatteryCore.c" "$root/AppleSmcBatteryPlan.c"
# The telemetry record has no .c of its own: it is a header, and compiling it
# here with no WDK in the include path is itself part of the contract -- an
# offline decoder can only be generated from a header that stands alone.
build_and_run "$compiler" smc-battery-telemetry AppleSmcBatteryTelemetryTests.c
build_and_run "$compiler" smc-battery-concurrency \
    AppleSmcBatteryConcurrencyTests.c \
    "$root/AppleSmcBatteryCore.c" "$root/AppleSmcBatteryPlan.c" -pthread

if command -v clang >/dev/null 2>&1; then
    build_and_run clang smc-battery-core-sanitize AppleSmcBatteryCoreTests.c \
        "$root/AppleSmcBatteryCore.c" -fsanitize=address,undefined
    build_and_run clang smc-battery-plan-sanitize AppleSmcBatteryPlanTests.c \
        "$root/AppleSmcBatteryCore.c" "$root/AppleSmcBatteryPlan.c" \
        -fsanitize=address,undefined
    build_and_run clang smc-battery-telemetry-sanitize \
        AppleSmcBatteryTelemetryTests.c -fsanitize=address,undefined

    # ThreadSanitizer, not AddressSanitizer, for the concurrency suite: the
    # thing being pinned is "the decode surface holds no shared mutable
    # state", and a hidden static would show up as a benign-looking race long
    # before it showed up as a wrong answer.  Probed rather than assumed --
    # TSan is not built for every host toolchain, and a missing sanitizer must
    # not be reported as a passing test.
    tsan_probe=$out/tsan-probe.c
    printf 'int main(void){return 0;}\n' > "$tsan_probe"
    if clang -fsanitize=thread "$tsan_probe" -o "$out/tsan-probe" \
        >/dev/null 2>&1; then
        build_and_run clang smc-battery-concurrency-tsan \
            AppleSmcBatteryConcurrencyTests.c \
            "$root/AppleSmcBatteryCore.c" "$root/AppleSmcBatteryPlan.c" \
            -pthread -fsanitize=thread
    else
        echo "note: ThreadSanitizer unavailable; concurrency suite ran" \
             "without it"
    fi
fi

# ---------------------------------------------------------------------------
# Source guard: the default I/O queue must stay parallel and unmanaged.
#
# AppleSmcBattery.c cannot be compiled on the host (it needs the WDK), so the
# single most dangerous line in the driver has no compiled test.  It is worth a
# text check anyway, because the failure mode is not a wrong battery reading --
# it is a machine that never finishes booting.  battc completes the WDM IRP
# itself, so the WDFREQUEST never returns to KMDF, so a
# WdfIoQueueDispatchSequential queue stops dispatching after the first battery
# IOCTL; the blocked caller can be holding the kernel's PnP notification
# ERESOURCE, and then all device enumeration stops.  Measured on J414s.
# ---------------------------------------------------------------------------
#
# Only the macro invocation itself is inspected (the call plus the line that
# carries its dispatch-type argument), never the whole file: the block comment
# above that call has to be free to name the wrong answer in order to explain
# why it is wrong.
binding=$root/AppleSmcBattery.c
dispatch=$(grep -A1 'WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE' "$binding" || true)
if [ -z "$dispatch" ]; then
    echo "FAIL: no default queue configuration found in AppleSmcBattery.c" >&2
    exit 1
fi
case "$dispatch" in
*WdfIoQueueDispatchSequential*)
    echo "FAIL: AppleSmcBattery.c configures its default queue as" \
         "WdfIoQueueDispatchSequential; battc completes IRPs outside KMDF," \
         "so a sequential queue stalls after the first IOCTL and hangs PnP" \
         "enumeration machine-wide" >&2
    exit 1
    ;;
esac
case "$dispatch" in
*WdfIoQueueDispatchParallel*) ;;
*)
    echo "FAIL: AppleSmcBattery.c does not configure its default queue as" \
         "WdfIoQueueDispatchParallel" >&2
    exit 1
    ;;
esac
if ! grep -q 'queueConfig.PowerManaged *= *WdfFalse' "$binding"; then
    echo "FAIL: AppleSmcBattery.c leaves the battery queue power-managed;" \
         "battery IOCTLs must be answerable outside D0 and the D0Exit drain" \
         "would wait on requests battc completed outside KMDF" >&2
    exit 1
fi
echo "AppleSmcBattery: queue dispatch guard passed (parallel, not" \
     "power-managed)"

# ---------------------------------------------------------------------------
# Source guard: no poll pass may leave the previous report in place.
#
# The other line in this driver that cannot be host-compiled and cannot fail
# loudly.  Until 0.4.0.0 the poll loop skipped the commit entirely when the SMC
# link was not open, so a link that went away left the last charge level, AC
# state and charging state published forever -- a battery that looked perfect
# and never changed again.  Observed on J414s as "the charger came out and
# Windows did not notice".
#
# Two properties, both one line each and both silently reversible by a
# well-meaning simplification:
#   1. the poll thread has an else-branch that commits a missed pass;
#   2. the class callbacks decide through AppleSmcBatteryReportIsLive(), which
#      is where the staleness rule lives, and not from Publishable directly.
# ---------------------------------------------------------------------------
missed=$(grep -A2 'AppleSmcBatteryPollOnce(context);' "$binding" || true)
case "$missed" in
*AppleSmcBatteryPollMissed*) ;;
*)
    echo "FAIL: AppleSmcBattery.c does not commit a missed poll pass; a pass" \
         "that cannot reach the SMC must degrade the report, not leave the" \
         "previous one published forever" >&2
    exit 1
    ;;
esac

live=$(grep -c 'AppleSmcBatteryReportIsLive' "$binding" || true)
if [ "$live" -lt 4 ]; then
    echo "FAIL: AppleSmcBattery.c has fewer than four references to" \
         "AppleSmcBatteryReportIsLive (its definition plus QueryTag," \
         "QueryInformation and QueryStatus); a class callback that reads" \
         "Publishable directly bypasses the staleness rule" >&2
    exit 1
fi
for callback in AppleSmcBatteryQueryTag AppleSmcBatteryQueryInformation \
                AppleSmcBatteryQueryStatus; do
    body=$(awk "/^${callback}\(/,/^\}/" "$binding")
    case "$body" in
    *AppleSmcBatteryReportIsLive*) ;;
    *)
        echo "FAIL: $callback does not go through" \
             "AppleSmcBatteryReportIsLive; a report nothing has refreshed is" \
             "as fabricated as one that was never complete" >&2
        exit 1
        ;;
    esac
done
echo "AppleSmcBattery: freshness guard passed (every pass commits, every" \
     "class callback gates on liveness)"
