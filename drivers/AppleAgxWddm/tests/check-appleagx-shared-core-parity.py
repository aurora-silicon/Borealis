#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Freeze the one-owner/shared-core boundary for the WDDM AGX front end."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PROJECT = ROOT.parents[1]
BUILD = (ROOT / "build-macos.sh").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
HARDWARE = (ROOT / "km" / "AppleAgxWddmHardware.c").read_text(encoding="utf-8")
FIRMWARE = (ROOT / "km" / "AppleAgxWddmFirmware.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(encoding="utf-8")
UAT = (ROOT / "km" / "AppleAgxWddmUat.c").read_text(encoding="utf-8")
PAGING_CORE = (ROOT / "core" / "agxw_paging.c").read_text(encoding="utf-8")
PAGING_HEADER = (ROOT / "core" / "agxw_paging.h").read_text(encoding="utf-8")
APPLEAGX_UAT = (
    PROJECT / "drivers" / "AppleAgxGpu" / "src" / "driver" / "uat.c"
).read_text(encoding="utf-8")
INF = (ROOT / "AppleAgxWddm.inx").read_text(encoding="utf-8")
INF_ACTIVE = "\n".join(line.split(";", 1)[0] for line in INF.splitlines())


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"appleagx-shared-core-parity: FAIL: {message}")


# These sources are the hardware protocol implementation. WDDM must compile
# them directly, not fork them under core/agxw_* or km/.
shared_sources = (
    "agx-bo-backing-core/agx_bo_backing.c",
    "agx-uat-core/agx_uat.c",
    "agx-resource-core/agx_resource.c",
    "agx-carveout-core/agx_carveout.c",
    "apple-pmgr-core/apple_pmgr.c",
    "agx-rtkit-transport-core/agx_rtkit_transport.c",
    "agx-initdata-core/agx_initdata.c",
    "agx-hwdata-iomap-core/agx_hwdata_iomap.c",
    "agx-cmdstream-core/agx_cmdstream.c",
    "agx-cmdstream-core/agx_heap.c",
    "agx-cmdstream-core/agx_heap_set.c",
    "agx-cmdstream-core/agx_queue.c",
    "agx-cmdstream-core/agx_queue_backing.c",
    "agx-cmdstream-core/agx_buffer_backing.c",
    "agx-cmdstream-core/agx_buffer_growth.c",
    "agx-cmdstream-core/agx_buffer_slot.c",
    "agx-cmdstream-core/agx_queue_tpc.c",
    "agx-cmdstream-core/agx_event_backing.c",
    "agx-cmdstream-core/agx_submission_owner.c",
    "agx-cmdstream-core/agx_event_drain.c",
    "agx-cmdstream-core/agx_event_completion.c",
    "agx-cmdstream-core/agx_submit_plan.c",
    "agx-cmdstream-core/agx_submission_memory.c",
    "agx-cmdstream-core/agx_submission_bindings.c",
    "agx-cmdstream-core/agx_submission_materialize.c",
    "agx-cmdstream-core/agx_submission_ring.c",
    "agx-cmdstream-core/agx_submission_ring_publish.c",
    "agx-cmdstream-core/agx_channel_publish.c",
    "agx-cmdstream-core/agx_notifier_threshold.c",
    "agx-cmdstream-core/agx_transport_commit.c",
    "agx-cmdstream-core/agx_publication_coordinator.c",
    "agx-cmdstream-core/agx_vm_heap.c",
    "agx-cmdstream-core/agx_compute_work.c",
    "agx-cmdstream-core/agx_render_work.c",
    "agx-time-core/agx_time.c",
)
for source in shared_sources:
    require(
        f'drivers/AppleAgxGpu/cores/{source}"' in BUILD,
        f"WDDM build no longer compiles shared {source}",
    )

shared_calls = {
    "hardware resource/carveout/PMGR": (
        HARDWARE,
        ("ntasi_agx_carveout_classify(", "apple_pmgr_gpu_power_up_traced("),
    ),
    "firmware initdata/io-map/RTKit/heap": (
        FIRMWARE,
        (
            "ntasi_agx_initdata_g14x_v13_5_build(",
            "ntasi_agx_iomap_build(",
            "ntasi_agx_rtkit_transport_boot(",
            "ntasi_agx_heap_set_init(",
        ),
    ),
    "queue backing/buffer/event/heap": (
        QUEUE,
        (
            "ntasi_agx_queue_create(",
            "ntasi_agx_buffer_growth_state",
            "ntasi_agx_event_backing_config",
            "ntasi_agx_heap_transaction",
        ),
    ),
    "submit materialization/publication/transport": (
        SUBMIT,
        (
            "ntasi_agx_submission_memory_plan_build(",
            "ntasi_agx_publication_coordinator_prepare(",
            "ntasi_agx_notifier_threshold_raise(",
            "ntasi_agx_transport_commit(",
        ),
    ),
    "completion owner/event protocol": (
        COMPLETION,
        (
            "ntasi_agx_submission_owner_record",
            "ntasi_agx_event_channel_live",
            "ntasi_agx_msg_is_rx_doorbell(",
        ),
    ),
    "UAT encoding": (
        UAT,
        ("ntasi_agx_uat_ttbr_decode(", "ntasi_agx_uat_path_snapshot"),
    ),
}
for seam, (text, needles) in shared_calls.items():
    for needle in needles:
        require(needle in text, f"{seam} stopped using shared primitive {needle}")

# User PTE permissions are an AGX-specific matrix. Both front ends must use the
# same shared derivation; conventional ARM AP/execute/cache interpretations can
# leave a present USC page with no GPU read permission.
require(
    "ntasi_agx_uat_user_protection(" in PAGING_CORE,
    "WDDM user PTEs stopped using shared AGX protection derivation",
)
require(
    "ntasi_agx_uat_user_protection(" in APPLEAGX_UAT,
    "AppleAgxGpu user PTEs stopped using shared AGX protection derivation",
)
for obsolete in (
    "AGXW_UAT_ATTR_NORMAL",
    "AGXW_UAT_ATTR_DEVICE",
    "AGXW_UAT_AP_RW",
    "AGXW_UAT_AP_RO",
    "AGXW_UAT_SH_INNER",
):
    require(
        obsolete not in PAGING_CORE and obsolete not in PAGING_HEADER,
        f"obsolete ARM-style WDDM protection constant returned: {obsolete}",
    )

# The production miniport is the sole AGX hardware owner. AppleDisplay is a
# separate DCP owner and therefore intentionally absent from these checks.
require("ACPI\\NTAS0024" in INF_ACTIVE, "WDDM package does not bind NTAS0024")
require(
    "ACPI\\NTAS0023" not in INF_ACTIVE,
    "WDDM package also binds legacy AGX node",
)
require("sole live AGX owner" in HEADER, "one-owner contract missing from header")

# Every CPU-authored private/GPU-RO/shared heap allocation is consumed by
# firmware.  Keep WDDM's cache direction identical to the proven AppleAgxGpu
# heap publisher; TRUE is reserved for invalidating firmware-written stamps.
flush_body = QUEUE[
    QUEUE.index("static VOID AgxwQueueFlushTransactionLocked(") :
    QUEUE.index("static NTSTATUS AgxwQueueEnsureTvbLocked(")
]
require(
    "KeFlushIoBuffers(block->Backing.Mdl, FALSE, TRUE);" in flush_body,
    "WDDM global heap publisher stopped using host-to-firmware writeback",
)
require(
    "KeFlushIoBuffers(block->Backing.Mdl, TRUE, TRUE);" not in flush_body,
    "WDDM global heap publisher uses firmware-to-host invalidation",
)

# Local WDDM portable code must remain an OS-policy front, not copied AGX
# protocol files with their original names.
shared_basenames = {Path(source).name for source in shared_sources}
duplicates = sorted(
    path.name
    for directory in (ROOT / "core", ROOT / "km")
    for path in directory.glob("*.c")
    if path.name in shared_basenames
)
require(not duplicates, f"forked shared AGX sources found: {', '.join(duplicates)}")

print(
    "appleagx-shared-core-parity: OK "
    f"({len(shared_sources)} shared sources; one NTAS0024 owner)"
)
