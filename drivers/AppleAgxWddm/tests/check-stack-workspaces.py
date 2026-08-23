#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Source invariants behind the linked ARM64 kernel-stack gate."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT.parent / "AppleAgxGpu"
DCP = ROOT.parent / "AppleDcp"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        sys.exit(f"stack-workspaces: FAIL: {message}")


caps = read(ROOT / "km/AppleAgxWddmCaps.c")
publication = read(
    GPU / "cores/agx-cmdstream-core/agx_publication_coordinator.c"
)
publication_h = read(
    GPU / "cores/agx-cmdstream-core/agx_publication_coordinator.h"
)
completion = read(GPU / "cores/agx-cmdstream-core/agx_event_completion.c")
completion_h = read(GPU / "cores/agx-cmdstream-core/agx_event_completion.h")
wddm_completion = read(ROOT / "core/agxw_completion.c")
wddm_submit = read(ROOT / "km/AppleAgxWddmSubmit.c")
wddm_queue = read(ROOT / "km/AppleAgxWddmQueue.c")
gpu_publication = read(GPU / "src/driver/publication.c")
gpu_completion = read(GPU / "src/driver/completion.c")
dcp_service = read(DCP / "AppleDcpServiceCore.c")
dcp_service_h = read(DCP / "AppleDcpServiceCore.h")

require(
    "struct agxw_paging_diagnostics diagnostics;" not in caps
    and "#define diagnostics (*diagnosticsOutput)" in caps
    and "RtlCopyMemory(Query->pOutputData, &diagnostics" not in caps,
    "QueryUmdPrivate rebuilt the append-only diagnostics on the kernel stack",
)
require(
    "struct ntasi_agx_publication_coordinator_transaction next;"
    not in publication
    and publication_h.count(
        "struct ntasi_agx_publication_coordinator_transaction *workspace"
    ) >= 2,
    "publication prepare/consume lacks distinct caller-owned workspace",
)
require(
    "CoordinatorScratch" in wddm_submit
    and "TransactionScratch" in gpu_publication,
    "a production publication caller lacks durable scratch",
)
require(
    "struct ntasi_agx_event_completion_transaction next;" not in completion
    and "prepare_diagnostic_in_place" in completion
    and "prepare_diagnostic_in_place" in completion_h,
    "event completion still constructs its plan on the stack",
)
require(
    "struct agxw_completion_transaction next;" not in wddm_completion
    and "CompletionScratch" in wddm_queue,
    "WDDM completion coordinator lacks serialized backend scratch",
)
require(
    "completionScratch" in gpu_completion
    and "completion, completionScratch" in gpu_completion,
    "AppleAgxGpu completion caller lacks nonpaged scratch",
)
require(
    "#define ASI_DCP_SERVICE_MAX_DEPTH 16u" in dcp_service_h
    and "depth >= ASI_DCP_SERVICE_MAX_DEPTH" in dcp_service,
    "linked gate's skip_value=16 recursion proof drifted from the parser",
)

print("stack-workspaces: OK (diagnostics/publication/completion are stack-bounded)")
