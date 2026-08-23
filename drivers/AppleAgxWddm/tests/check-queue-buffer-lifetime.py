#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin the WDDM queue-persistent Buffer/TVB ownership boundary."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text()
QUEUE_HEADER = (ROOT / "core" / "agxw_queue.h").read_text()
QUEUE_CORE = (ROOT / "core" / "agxw_queue.c").read_text()
MATERIALIZER = (
    ROOT.parent
    / "AppleAgxGpu"
    / "cores"
    / "agx-cmdstream-core"
    / "agx_submission_materialize.c"
).read_text()
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text()
BUILD = (ROOT / "build-macos.sh").read_text()


def require(fragment: str, where: str = "queue backend") -> None:
    if fragment not in QUEUE:
        raise SystemExit(f"queue-buffer-lifetime: missing {where}: {fragment}")


for field in (
    "struct ntasi_agx_vm_heap_transaction BufferVmTransaction;",
    "struct agxw_queue_buffer_materialized BufferMaterialized;",
    "struct ntasi_agx_buffer_slot_queue BufferSlot;",
    "struct ntasi_agx_buffer_slot_allocator BufferSlots;",
    "struct ntasi_agx_devctrl_destroy_transaction HeapFlushTransaction;",
    "struct ntasi_agx_heap_garbage_snapshot HeapFlushGarbage;",
    "uint32_t FirmwareQueueId;",
    "uint64_t NextFirmwareQueueId;",
):
    require(field)

# Firmware queue identity is not the recyclable WDDM ContextId.  Linux Asahi
# allocates one global Queue ID and carries it through QueueInfo/notifier,
# Start* event_generation, and the work client sequence.  Pin that split so a
# later logical queue lifetime cannot inherit firmware state from an old one.
for token in (
    "state->NextFirmwareQueueId = 2u;",
    "AgxwQueueReserveFirmwareIdLocked(",
    "runtime->FirmwareQueueId = firmware_queue_id;",
    "firmware_queue_id, Description->priority, workspace->Views,",
    "runtime->Materialized.config.queue_id != runtime->FirmwareQueueId",
    "View->FirmwareQueueId = runtime->FirmwareQueueId;",
    "resources.firmware_queue_id = View->FirmwareQueueId;",
):
    require(token, "firmware queue identity")
for token in (
    "int agxw_queue_firmware_id_reserve(",
    "if (next < 2u || next > UINT32_MAX)",
    "*next_id = next + 1u;",
):
    if token not in QUEUE_CORE:
        raise SystemExit(
            f"queue-buffer-lifetime: missing monotonic ID core: {token}"
        )
if MATERIALIZER.count("config.queue_id = resources->firmware_queue_id;") != 1:
    raise SystemExit("queue-buffer-lifetime: compute event generation is not firmware-global")
if MATERIALIZER.count("queue_id = resources->firmware_queue_id;") != 3:
    raise SystemExit("queue-buffer-lifetime: render/compute firmware identities drifted")
if "reservation->queue_id != resources->queue_id" not in MATERIALIZER:
    raise SystemExit("queue-buffer-lifetime: logical ledger identity was conflated")

for private_role, shared_role in (
    ("AGXW_QUEUE_ROLE_NOTIFIER_LIST", "NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST"),
    ("AGXW_QUEUE_ROLE_THRESHOLD", "NTASI_AGX_QUEUE_MEMORY_THRESHOLD"),
    ("AGXW_QUEUE_ROLE_NOTIFIER", "NTASI_AGX_QUEUE_MEMORY_NOTIFIER"),
    ("AGXW_QUEUE_ROLE_GPU_CONTEXT", "NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT"),
    ("AGXW_QUEUE_ROLE_PIPE_GPU_BUFFER", "NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER"),
    ("AGXW_QUEUE_ROLE_PIPE_RING_STATE", "NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE"),
    ("AGXW_QUEUE_ROLE_PIPE_RING", "NTASI_AGX_QUEUE_MEMORY_PIPE_RING"),
    ("AGXW_QUEUE_ROLE_PIPE_INFO", "NTASI_AGX_QUEUE_MEMORY_PIPE_INFO"),
):
    alias = f"#define {private_role} {shared_role}"
    if alias not in QUEUE_HEADER:
        raise SystemExit(
            "queue-buffer-lifetime: queue role is not an alias of the shared "
            f"queue-memory namespace: {private_role} -> {shared_role}"
        )
if "enum agxw_queue_role" in QUEUE_HEADER:
    raise SystemExit(
        "queue-buffer-lifetime: a private queue-role enum would re-derive shared identity"
    )

for call in (
    "agxw_queue_buffer_plan_build(\n        &workspace->Specs[AGXW_QUEUE_OBJECT_COUNT]);",
    "agxw_queue_buffer_vm_plan_build(workspace->BufferVmSpecs);",
    "AgxwQueueBufferVmPrepareLocked(",
    "agxw_queue_buffer_materialize(",
    "ntasi_agx_buffer_slot_queue_shutdown(",
    "ntasi_agx_devctrl_destroy_transaction_init(",
    "ntasi_agx_heap_garbage_snapshot(",
    "ntasi_agx_devctrl_destroy_prepare(",
    "ntasi_agx_devctrl_destroy_write(",
    "ntasi_agx_devctrl_destroy_publish(",
    "ntasi_agx_devctrl_destroy_mark_sent(",
    "ntasi_agx_devctrl_destroy_observe(",
    "ntasi_agx_heap_garbage_collect(",
    "ntasi_agx_destroy_context_cache_flush_init(",
    "ntasi_agx_heap_garbage_flush_required(",
    "AgxwQueueHeapFlushFirmwareCacheLocked(",
    "AgxwQueueHeapEnsureNodeCapacityLocked(",
):
    require(call)

# Creating a user context runs on dxgkrnl's already-deep kernel stack.  Keep
# the queue graph plans/views in a transient nonpaged workspace; the ARM64
# object gate in build-macos.sh additionally pins the compiled frame size.
create_start = QUEUE.index("static int32_t AgxwQueueCreate(")
create_end = QUEUE.index("static int32_t AgxwQueueDestroy(", create_start)
create = QUEUE[create_start:create_end]
for token in (
    "typedef struct _AGXW_QUEUE_CREATE_WORKSPACE",
    "AGXW_QUEUE_WORKSPACE_TAG",
    "POOL_FLAG_NON_PAGED, sizeof(*workspace), AGXW_QUEUE_WORKSPACE_TAG",
    "RtlSecureZeroMemory(workspace, sizeof(*workspace));",
):
    require(token, "CreateContext stack workspace")
for forbidden in (
    "specs[AGXW_QUEUE_PERSISTENT_GLOBAL_COUNT]",
    "views[AGXW_QUEUE_OBJECT_COUNT]",
    "buffer_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT]",
    "buffer_vm_specs[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT]",
    "buffer_vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT]",
):
    if forbidden in create:
        raise SystemExit(
            f"queue-buffer-lifetime: large CreateContext stack array returned: {forbidden}"
        )

vm_publish = QUEUE.index("ntasi_agx_vm_heap_transaction_publish(")
global_publish = QUEUE.index(
    "ntasi_agx_heap_transaction_publish(", vm_publish
)
if vm_publish >= global_publish:
    raise SystemExit("queue-buffer-lifetime: VM backing must publish first")

destroy = QUEUE.index("static int32_t AgxwQueueDestroy(")
destroy_transport = QUEUE.index(
    "AgxwQueueDestroyFirmwareContextLocked(\n"
    "            adapter, runtime, &destroy_stage)", destroy
)
slot_shutdown = QUEUE.index("ntasi_agx_buffer_slot_queue_shutdown(", destroy)
global_retire = QUEUE.index("ntasi_agx_heap_transaction_retire(", destroy)
vm_retire = QUEUE.index("ntasi_agx_vm_heap_transaction_retire(", destroy)
if not (
    destroy_transport < slot_shutdown < global_retire
    and slot_shutdown < vm_retire
):
    raise SystemExit("queue-buffer-lifetime: scenes must drain before backing")

destroy_helper = QUEUE[
    QUEUE.index("static NTSTATUS AgxwQueueDestroyFirmwareContextLocked("):
    destroy
]
for stage in range(51, 67):
    token = f"*FailureStage = {stage}u;"
    if token not in destroy_helper:
        raise SystemExit(
            f"queue-buffer-lifetime: missing DestroyContext failure stage {stage}"
        )
if "*FailureStage = 100u;" not in destroy_helper:
    raise SystemExit(
        "queue-buffer-lifetime: missing DestroyContext success stage"
    )
for before, after in (
    ("ntasi_agx_heap_garbage_snapshot(", "ntasi_agx_devctrl_destroy_prepare("),
    ("ntasi_agx_devctrl_destroy_prepare(", "ntasi_agx_devctrl_destroy_write("),
    ("ntasi_agx_devctrl_destroy_write(", "ntasi_agx_devctrl_destroy_publish("),
    ("ntasi_agx_devctrl_destroy_publish(", "ntasi_agx_devctrl_destroy_mark_sent("),
    ("ntasi_agx_devctrl_destroy_mark_sent(", "ntasi_agx_devctrl_destroy_observe("),
    ("ntasi_agx_devctrl_destroy_observe(", "ntasi_agx_heap_garbage_collect("),
):
    if destroy_helper.index(before) >= destroy_helper.index(after):
        raise SystemExit(
            f"queue-buffer-lifetime: DestroyContext order drifted: {before} -> {after}"
        )

# Long-lived queues retire private/GPU-RO submit objects into firmware-cache
# quarantine. Capacity pressure must issue the shared ff/ff/null cache-flush
# DestroyContext and collect only its pre-command snapshot before opening the
# next global heap transaction. This is what prevents the 512-node allocator
# from failing a healthy ~335th mixed render/compute submit.
global_prepare_start = QUEUE.index(
    "static NTSTATUS AgxwQueueSubmitGlobalPrepareLocked("
)
global_prepare_end = QUEUE.index(
    "static NTSTATUS AgxwQueueSubmitVmPrepareLocked(", global_prepare_start
)
global_prepare = QUEUE[global_prepare_start:global_prepare_end]
capacity = global_prepare.index("AgxwQueueHeapEnsureNodeCapacityLocked(")
begin = global_prepare.index("ntasi_agx_heap_transaction_begin(")
if capacity >= begin:
    raise SystemExit(
        "queue-buffer-lifetime: allocator pressure check must precede begin"
    )

flush_start = QUEUE.index(
    "static NTSTATUS AgxwQueueHeapFlushFirmwareCacheLocked("
)
flush_end = QUEUE.index(
    "static NTSTATUS AgxwQueueHeapEnsureNodeCapacityLocked(", flush_start
)
flush = QUEUE[flush_start:flush_end]
for before, after in (
    ("ntasi_agx_heap_garbage_snapshot(",
     "ntasi_agx_destroy_context_cache_flush_init("),
    ("ntasi_agx_destroy_context_cache_flush_init(",
     "ntasi_agx_devctrl_destroy_prepare("),
    ("ntasi_agx_devctrl_destroy_prepare(",
     "ntasi_agx_devctrl_destroy_write("),
    ("ntasi_agx_devctrl_destroy_write(",
     "ntasi_agx_devctrl_destroy_publish("),
    ("ntasi_agx_devctrl_destroy_publish(",
     "ntasi_agx_devctrl_destroy_mark_sent("),
    ("ntasi_agx_devctrl_destroy_mark_sent(",
     "ntasi_agx_devctrl_destroy_observe("),
    ("ntasi_agx_devctrl_destroy_observe(",
     "ntasi_agx_heap_garbage_collect("),
):
    if flush.index(before) >= flush.index(after):
        raise SystemExit(
            f"queue-buffer-lifetime: cache-flush order drifted: {before} -> {after}"
        )

if '"$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_slot.c"' not in BUILD:
    raise SystemExit("queue-buffer-lifetime: buffer slot core is not linked")
for token in (
    '"$out/AppleAgxWddmQueue.obj"',
    'AgxwQueueCreate ARM64 frame',
    'frame > 0x200',
):
    if token not in BUILD:
        raise SystemExit(
            f"queue-buffer-lifetime: missing compiled stack-frame gate: {token}"
        )

# A render submission predicts InitBuffer before reservation, grows TVB and
# acquires Scenes before materialization, and transfers both Scenes and the TPC
# generation into completion-retired backing.  This is the same ownership
# shape as the proven AppleAgxGpu path, not a compute-only shortcut.
for token in (
    "AgxwQueuePredictInitBufferLocked(",
    "AgxwQueueEnsureTvbForRenderLocked(",
    "AgxwQueueSceneBeginLocked(",
    "AgxwQueueTpcCurrentSizeLocked(",
    "AgxwQueueSubmitTransactionReserveLocked(",
    "AgxwQueueSubmitTransactionMaterializeLocked(",
    "AgxwSubmitScenesRollbackLocked(",
):
    if token not in SUBMIT:
        raise SystemExit(f"queue-buffer-lifetime: missing render path: {token}")

for token in (
    "struct ntasi_agx_vm_heap_transaction TpcVmTransaction;",
    "AgxwQueueSubmitTpcPrepareLocked(",
    "AgxwQueueTpcPublishLocked(",
    "AgxwQueueTpcCompleteLocked(",
    "AgxwQueueSubmitScenesReleaseLocked(",
):
    require(token, "render completion ownership")

# A successful InitBuffer establishes the queue Buffer's sticky firmware-slot
# token.  Upstream drops the active Guard when the last Scene completes but
# retains last_token, so the next Scene can reacquire the same slot without a
# new InitBuffer.  Only a rebind that never became a successful submission may
# invalidate that token.  Pin the WDDM success/fault split at the backing
# retirement boundary; unconditionally invalidating here caused a 127-slot
# rotation and one InitBuffer on every frame.
release_start = QUEUE.index(
    "static NTSTATUS AgxwQueueSubmitScenesReleaseLocked("
)
release_end = QUEUE.index(
    "static NTSTATUS AgxwQueueSubmitTpcDisposeLocked(", release_start
)
release = QUEUE[release_start:release_end]
if "BOOLEAN InvalidateRebind" not in release:
    raise SystemExit(
        "queue-buffer-lifetime: scene release lost explicit rebind outcome"
    )
if "Backing->RebindMask != 0u && InvalidateRebind" not in release:
    raise SystemExit(
        "queue-buffer-lifetime: successful scene still invalidates sticky slot"
    )

abort_start = QUEUE.index("NTSTATUS AgxwQueueSubmitBackingAbortLocked(")
abort_end = QUEUE.index(
    "static NTSTATUS AgxwQueueSubmitBackingOperationReleaseLocked(",
    abort_start,
)
abort = QUEUE[abort_start:abort_end]
if "Adapter, Backing, TRUE" not in abort:
    raise SystemExit(
        "queue-buffer-lifetime: unpublished rebind no longer invalidates"
    )

retire_start = QUEUE.index("NTSTATUS AgxwQueueSubmitBackingRetireLocked(")
retire_end = QUEUE.index(
    "NTSTATUS AgxwQueueSubmitBackingAttachTokenLocked(", retire_start
)
retire = QUEUE[retire_start:retire_end]
if "Backing->CompletionSucceeded ? FALSE : TRUE" not in retire:
    raise SystemExit(
        "queue-buffer-lifetime: completed/faulted rebind outcome is conflated"
    )
finalize_start = QUEUE.index(
    "NTSTATUS AgxwQueueSubmitBackingFinalizeWritebackTokenLocked("
)
finalize_end = QUEUE.index(
    "static NTSTATUS AgxwQueueSubmitScenesReleaseLocked(", finalize_start
)
finalize = QUEUE[finalize_start:finalize_end]
if "backing->CompletionSucceeded = Succeeded ? TRUE : FALSE;" not in finalize:
    raise SystemExit(
        "queue-buffer-lifetime: terminal success is not frozen before retire"
    )

reserve = SUBMIT.index("AgxwQueueSubmitTransactionReserveLocked(")
grow = SUBMIT.index("AgxwQueueEnsureTvbForRenderLocked(", reserve)
scene = SUBMIT.index("AgxwQueueSceneBeginLocked(", grow)
materialize = SUBMIT.index("AgxwQueueSubmitTransactionMaterializeLocked(", scene)
if not reserve < grow < scene < materialize:
    raise SystemExit("queue-buffer-lifetime: render reservation order drifted")

print("queue-buffer-lifetime: OK (Buffer/TVB/Scene/TPC render lifetime pinned)")
