#!/usr/bin/env python3
"""Windows Honeykrisp must budget the GPU as UMA, not as fixed AGBP."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
OLD_HEAP = (ROOT / "patches/0074-default-sysmem-heap-to-agbp-capacity.patch").read_text()
OLD_BUDGET = (ROOT / "patches/0075-advertise-memory-budget.patch").read_text()
RESTORE = (ROOT / "patches/0090-restore-dynamic-UMA-memory-budget.patch").read_text()
BUILD = (ROOT / "build-windows.sh").read_text()


def removed_lines(patch: str) -> str:
    return "\n".join(
        line[1:]
        for line in patch.splitlines()
        if line.startswith("-") and not line.startswith("---")
    )


removed = removed_lines(RESTORE)

# These historical policies must be removed after their original patches.
assert "pdev->sysmem = 640ull * 1024ull * 1024ull;" in OLD_HEAP
assert "pdev->sysmem = 640ull * 1024ull * 1024ull;" in removed
assert "percent = 1.0f;" in OLD_BUDGET
assert "percent = 1.0f;" in removed
assert "agx_d3dkmt_pool_free_bytes" in OLD_BUDGET
assert "agx_d3dkmt_pool_free_bytes" in removed
assert "HK_POOL_BUDGET" in removed

# The resulting path is Mesa's normal UMA implementation: a static heap sized
# from total RAM and a live budget sized from Windows' available-memory query.
assert "return os_get_gpu_heap_size(" in RESTORE
assert "float percent = 0.9f;" in RESTORE
assert ".EXT_memory_budget = true" in OLD_BUDGET
assert "budget = MAX2(budget, MIN2(heap->size, 1ull << 20));" in RESTORE

# Patch order is load-bearing: 0090 deliberately retires policy introduced by
# 0074/0075 after every later queue/synchronization correction is present.
assert BUILD.index("0074-default-sysmem-heap-to-agbp-capacity.patch") < BUILD.index(
    "0075-advertise-memory-budget.patch"
)
assert BUILD.index("0089-signal-binary-empty-submit-output.patch") < BUILD.index(
    "0090-restore-dynamic-UMA-memory-budget.patch"
)
assert "0030 through 0090" in BUILD

print("dynamic UMA budget contract: PASS")
