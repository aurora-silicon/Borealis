#!/usr/bin/env python3
"""Pin cache-quarantine collection to acknowledged DestroyContext."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers" / "AppleAgxGpu" / "src" / "driver"
CORE = (
    ROOT
    / "drivers"
    / "AppleAgxGpu"
    / "cores"
    / "agx-cmdstream-core"
)


def function_body(text: str, name: str) -> str:
    match = re.search(
        rf"(?:^|\n)[^\n;{{}}]*\b{name}\s*\([^;]*?\)\s*\{{",
        text,
        re.S,
    )
    if match is None:
        raise AssertionError(f"missing function {name}")
    start = match.start()
    brace = text.index("{", match.start())
    depth = 0
    for index in range(brace, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
    raise AssertionError(f"unterminated function {name}")


class HeapGarbageContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.heap_set = (CORE / "agx_heap_set.c").read_text()
        cls.heap_header = (CORE / "agx_heap_set.h").read_text()
        cls.queue_memory = (DRIVER / "queue_memory.c").read_text()
        cls.recovery = (DRIVER / "recovery.c").read_text()
        cls.heap = (DRIVER / "heap.c").read_text()
        cls.agxkmd = (DRIVER / "agxkmd.h").read_text()
        cls.cmdstream = (CORE / "agx_cmdstream.c").read_text()

    def test_snapshot_names_only_cache_quarantined_classes(self) -> None:
        body = function_body(
            self.heap_set, "ntasi_agx_heap_garbage_snapshot"
        )
        self.assertIn("NTASI_AGX_HEAP_PRIVATE", body)
        self.assertIn("NTASI_AGX_HEAP_GPU_RO", body)
        self.assertNotIn("NTASI_AGX_HEAP_SHARED]", body)
        self.assertIn("quarantine_count", body)
        self.assertIn("quarantined_bytes", body)

    def test_collection_preflights_both_classes_then_takes_exact_counts(self) -> None:
        body = function_body(
            self.heap_set, "ntasi_agx_heap_garbage_collect"
        )
        private_check = body.index(
            "snapshot->private_count > private_heap->quarantine_count"
        )
        gpu_ro_check = body.index(
            "snapshot->gpu_ro_count > gpu_ro_heap->quarantine_count"
        )
        first_collect = body.index("ntasi_agx_heap_collect_garbage(")
        self.assertLess(private_check, first_collect)
        self.assertLess(gpu_ro_check, first_collect)
        self.assertIn("snapshot->private_count", body[first_collect:])
        self.assertIn("snapshot->gpu_ro_count", body[first_collect:])

    def test_queue_persists_snapshot_across_destroy_retry(self) -> None:
        self.assertIn(
            "struct ntasi_agx_heap_garbage_snapshot ContextDestroyGarbage;",
            self.queue_memory,
        )
        snapshot = function_body(
            self.queue_memory, "AgxkmdQueueMemoryContextDestroySnapshot"
        )
        retry = snapshot.index(
            "Runtime->ContextDestroy.state != "
            "NTASI_AGX_DEVCTRL_DESTROY_IDLE"
        )
        read = snapshot.index("OutContext->ctx_23")
        take = snapshot.index("AgxkmdHeapGarbageSnapshot(")
        self.assertLess(retry, read)
        self.assertLess(read, take)
        self.assertIn("ContextDestroyGarbageSnapshotted", snapshot)

    def test_ack_collects_before_queue_retirement_is_licensed(self) -> None:
        destroy = function_body(
            self.recovery, "AgxkmdRecoveryDestroyContext"
        )
        self.assertIn(
            "AgxkmdQueueMemoryCollectContextGarbage(Dev, Runtime)", destroy
        )
        collect = function_body(
            self.queue_memory, "AgxkmdQueueMemoryCollectContextGarbage"
        )
        self.assertIn("NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED", collect)
        self.assertIn("AgxkmdHeapGarbageCollect(", collect)
        mark = function_body(
            self.queue_memory, "AgxkmdQueueMemoryMarkContextDestroyed"
        )
        self.assertIn("ContextDestroyGarbageCollected", mark)

    def test_cache_flush_sentinel_is_exact_not_a_generic_null_context(self) -> None:
        init = function_body(
            self.cmdstream, "ntasi_agx_destroy_context_cache_flush_init"
        )
        identify = function_body(
            self.cmdstream, "ntasi_agx_destroy_context_is_cache_flush"
        )
        pack = function_body(
            self.cmdstream, "ntasi_agx_pack_device_control_destroy_context"
        )
        self.assertIn("context->ctx_0 = 0xffu", init)
        self.assertIn("context->ctx_1 = 0xffu", init)
        self.assertIn("context->gpu_context_dva == 0", identify)
        self.assertIn("context->ctx_4 == 0", identify)
        self.assertIn("context->ctx_23 == 0", identify)
        self.assertIn("ntasi_agx_destroy_context_is_cache_flush", pack)

    def test_pressure_flush_happens_before_heap_transaction_begins(self) -> None:
        ensure = function_body(self.heap, "AgxkmdHeapEnsureNodeCapacity")
        prepare = function_body(self.heap, "AgxkmdHeapTransactionPrepare")
        self.assertIn("active_count + heap->quarantine_count", ensure)
        self.assertIn("NTASI_AGX_HEAP_MAX_NODES - used", ensure)
        self.assertIn("AgxkmdRecoveryFlushFirmwareCache(Dev)", ensure)
        preflight = prepare.index("AgxkmdHeapEnsureNodeCapacity(")
        begin = prepare.index("ntasi_agx_heap_transaction_begin(")
        self.assertLess(preflight, begin)

    def test_cache_flush_retains_snapshot_until_ack_and_collection(self) -> None:
        self.assertIn(
            "struct ntasi_agx_devctrl_destroy_transaction "
            "HeapFlushTransaction;",
            self.agxkmd,
        )
        flush = function_body(
            self.recovery, "AgxkmdRecoveryFlushFirmwareCache"
        )
        snapshot = flush.index("AgxkmdHeapGarbageSnapshot(")
        prepare = flush.index("ntasi_agx_devctrl_destroy_prepare(")
        acknowledged = flush.index(
            "NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED"
        )
        collect = flush.index("AgxkmdHeapGarbageCollect(")
        reset = flush.index("ntasi_agx_devctrl_destroy_transaction_init(")
        self.assertLess(snapshot, prepare)
        self.assertLess(acknowledged, collect)
        self.assertLess(collect, reset)


if __name__ == "__main__":
    unittest.main()
