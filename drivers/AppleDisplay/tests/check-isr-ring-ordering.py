#!/usr/bin/env python3
"""Pin the ARM64 ISR ring publication and unified DPC lifetime contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CORE = (ROOT / "AppleDisplayIsrCore.c").read_text(encoding="utf-8")
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")
AGX = (
    ROOT.parent / "AppleAgxWddm" / "km" / "AppleAgxWddm.c"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"isr-ring-ordering: FAIL: {message}")


def block(source: str, start: str, end: str) -> str:
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def last_block(source: str, start: str, end: str) -> str:
    begin = source.rindex(start)
    return source[begin:source.index(end, begin)]


checks = 0

push = block(CORE, "bool asi_disp_isr_ring_push(",
             "bool asi_disp_isr_ring_pop(")
payload = push.index("ring->entries[index].payload = payload;")
endpoint = push.index("ring->entries[index].endpoint = endpoint;", payload)
head_release = push.index(
    "__atomic_store_n(&ring->head, head + 1u, __ATOMIC_RELEASE);",
    endpoint,
)
require(payload < endpoint < head_release,
        "producer publishes head before both entry fields")
require("__atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE)" in push,
        "producer can reuse a slot without acquiring consumer tail")
checks += 2

pop = block(CORE, "bool asi_disp_isr_ring_pop(",
            "enum asi_disp_isr_action asi_disp_isr_classify(")
head_acquire = pop.index(
    "__atomic_load_n(&ring->head, __ATOMIC_ACQUIRE)")
copy = pop.index("*out = ring->entries[index];", head_acquire)
tail_release = pop.index(
    "__atomic_store_n(&ring->tail, tail + 1u, __ATOMIC_RELEASE);",
    copy,
)
require(head_acquire < copy < tail_release,
        "consumer releases tail before copying the published entry")
checks += 1

owned_isr = block(
    DISPLAY,
    "static BOOLEAN AppleDisplayInterruptRoutineOwned(",
    "static BOOLEAN AppleDisplayInterruptRoutine(",
)
push_call = owned_isr.index("asi_disp_isr_ring_push(")
classify = owned_isr.index("asi_disp_isr_classify(", push_call)
require("KeMemoryBarrier" not in owned_isr[push_call:classify],
        "platform adds a redundant or misordered barrier after ring push")
queue_bit = owned_isr.index(
    "InterlockedCompareExchange(&AppleDisplayDpcQueued, 1, 0)",
    classify,
)
embedded_gate = owned_isr.index(
    "if (!Device->EmbeddedSuppressNotifyDpc)", queue_bit)
direct_queue = owned_isr.index("DxgkCbQueueDpc(", embedded_gate)
require(classify < queue_bit < embedded_gate < direct_queue,
        "embedded display bypasses the outer scheduler generation")
checks += 2

outer_isr = block(AGX, "static BOOLEAN AgxwInterruptRoutine(",
                  "_Use_decl_annotations_\nstatic VOID AgxwDpcRoutine(")
child_claim = outer_isr.index("AppleDisplayLibraryInterruptRoutine(")
outer_publish = outer_isr.index("AgxwCompletionQueueDpc(adapter)", child_claim)
require(child_claim < outer_publish,
        "unified display claim does not publish an outer DPC generation")
checks += 1

outer_dpc = block(AGX, "static VOID AgxwDpcRoutine(",
                  "_Use_decl_annotations_\nstatic NTSTATUS AgxwQueryChildRelations(")
loop = outer_dpc.index("for (pass = 0u;")
child_drain = outer_dpc.index("AppleDisplayLibraryDpcRoutine(", loop)
gpu_gate = outer_dpc.index("if (!stopping)", loop)
require(child_drain < gpu_gate,
        "outer stop gate can skip the child queued bit and rundown release")
checks += 1

stop_async = last_block(
    DISPLAY,
    "static NTSTATUS AppleDisplayStopAsyncConsumers(",
    "static BOOLEAN AppleDisplayReleaseAsyncOwner(",
)
close = stop_async.index("AppleDisplayArmIsrRingInternal(Device, FALSE)")
wait = stop_async.index("&AppleDisplayDpcQueued, 0, 0", close)
worker = stop_async.index("AppleDisplayRingWorkerTeardown(Device)", wait)
detach = stop_async.index("AppleDisplayDcpepRingAttach(NULL)", worker)
require(close < wait < worker < detach,
        "async teardown detaches storage before queued child DPC and worker drain")
checks += 1

print(f"isr-ring-ordering: OK ({checks} checks)")
