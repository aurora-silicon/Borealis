#!/usr/bin/env python3
"""Pin the PASSIVE prior-event completion-drain lock contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"prior-event-drain: FAIL: {message}")


helper = SUBMIT.index(
    "static NTSTATUS AgxwSubmitWaitForPriorEventsRetirementLocked(")
helper_end = SUBMIT.index("\nstatic ", helper + 1)
body = SUBMIT[helper:helper_end]

query = body.index("AgxwQueueQueryPriorEventsLocked(")
release = body.index("ExReleasePushLockExclusive(&Adapter->DeviceLock)")
leave = body.index("KeLeaveCriticalRegion()", release)
drain = body.index("AgxwCompletionDrainApplicationRing(Adapter)", leave)
# The sleep itself is wrapped so its elapsed time can be counted separately
# from real work -- SUBMIT_PERF ticks is QPC wall-clock and cannot tell them
# apart. The ordering contract this file pins is unchanged: the delay must
# still fall between the lock-free drain and the reacquire.
delay = body.index("AgxwSubmitDelayCounted(", drain)
enter = body.index("KeEnterCriticalRegion()", delay)
reacquire = body.index(
    "ExAcquirePushLockExclusive(&Adapter->DeviceLock)", enter)
resolve = body.index("AgxwResolveSubmitContextLocked(", reacquire)
last_identity = body.index("refreshed.VmId != vm_id", resolve)
view_refresh = body.index("*View = refreshed", last_identity)
fatal = body.index(
    "!NT_SUCCESS(drain_status) && drain_status != STATUS_RETRY",
    view_refresh,
)
fatal_return = body.index("return drain_status;", fatal)

require(
    query < release < leave < drain < delay < enter < reacquire
    < resolve < last_identity < view_refresh < fatal < fatal_return,
    "drain must run only in the bounded PASSIVE lock-free window and fatal status must wait for revalidation",
)
require(
    "return " not in body[release:reacquire],
    "a lock-free path can return without reacquiring DeviceLock",
)
require(
    "drain_status != STATUS_RETRY" in body[fatal:fatal_return],
    "drain-owner contention must remain a nonfatal retry",
)

print("prior-event-drain: PASS")
