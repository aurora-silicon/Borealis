#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Lock AppleDisplay's closed DMM cofunctional mode-set contract."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")


def function_body(name: str) -> str:
    match = re.search(
        rf"^static\s+[^;{{}}]*\b{re.escape(name)}\s*\([^;{{}}]*\)\s*\{{",
        DISPLAY,
        re.MULTILINE,
    )
    if match is None:
        raise AssertionError(f"definition not found: {name}")

    opening = match.end() - 1
    depth = 0
    for index in range(opening, len(DISPLAY)):
        if DISPLAY[index] == "{":
            depth += 1
        elif DISPLAY[index] == "}":
            depth -= 1
            if depth == 0:
                return DISPLAY[match.start() : index + 1]
    raise AssertionError(f"unterminated definition: {name}")


source_match = function_body("AppleDisplaySourceModeMatches")
source_add = function_body("AppleDisplayAddSourceModes")
target_match = function_body("AppleDisplayTargetModeMatches")
source_pack = function_body("AppleDisplayPackSourceModeFields")
target_pack = function_body("AppleDisplayPackTargetModeFields")
source_record = function_body("AppleDisplayRecordSourceModeCensus")
target_record = function_body("AppleDisplayRecordTargetModeCensus")
recommend = function_body("AppleDisplayRecommendFunctionalVidPn")
enum_cofunc = function_body("AppleDisplayEnumVidPnCofuncModalityInner")
source_needs_rebuild = function_body("AppleDisplaySourceModeSetNeedsRebuild")
target_needs_rebuild = function_body("AppleDisplayTargetModeSetNeedsRebuild")
target_add = function_body("AppleDisplayAddSingleTargetMode")
monitor = function_body("AppleDisplayRecommendMonitorModesInner")
commit = function_body("AppleDisplayCommitVidPnInner")


def assert_needs_rebuild_protocol(
    body: str, matcher: str, invalid_set_status: str
) -> None:
    """Tie the portable iterator fixture to the production callback order."""

    initial_true = body.index("*NeedsRebuild = TRUE;")
    acquire_first = body.index("pfnAcquireFirstModeInfo")
    initial_false = body.index("*NeedsRebuild = FALSE;")
    match = body.index(matcher)
    acquire_next = body.index("pfnAcquireNextModeInfo")
    release_current = body.index("pfnReleaseModeInfo(hModeSet, Mode)")
    release_failure = body.index("if (!NT_SUCCESS(ReleaseStatus))")
    no_more = body.index(
        "if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET)",
        release_failure,
    )
    next_failure = body.index("if (!NT_SUCCESS(Status))", no_more)
    null_next = body.index("if (Next == NULL)", next_failure)

    assert initial_true < acquire_first < initial_false < match
    assert match < acquire_next < release_current < release_failure
    assert release_failure < no_more < next_failure < null_next
    release_failure_body = body[release_failure:no_more]
    assert "if (Next != NULL)" in release_failure_body
    assert "pfnReleaseModeInfo(hModeSet, Next)" in release_failure_body
    assert "return ReleaseStatus;" in release_failure_body
    assert f"return {invalid_set_status};" in body[null_next:]
    assert "(NT_SUCCESS(Status) && Mode == NULL)" in body
    assert body.count("*NeedsRebuild = TRUE;") == 2


assert_needs_rebuild_protocol(
    source_needs_rebuild,
    "AppleDisplaySourceModeMatches",
    "STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET",
)
assert_needs_rebuild_protocol(
    target_needs_rebuild,
    "AppleDisplayTargetModeMatches",
    "STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET",
)

# Driver-created sets remain concrete.  Existing DMM-owned constraints may
# canonicalize pixel format and RGB color basis independently; the matcher must
# accept the full byte-compatible cross-product (plus UNINITIALIZED) without
# requiring a particular mode identity or preference.
assert source_add.count("pfnAddMode(hModeSet, Mode)") == 2
assert "D3DDDIFMT_A8R8G8B8" in source_add
assert "D3DKMDT_CB_SCRGB" in source_add
assert "D3DDDIFMT_X8R8G8B8" in source_add
assert "D3DKMDT_CB_SRGB" in source_add

assert "Format->PixelFormat == D3DDDIFMT_A8R8G8B8" in source_match
assert "Format->PixelFormat == D3DDDIFMT_X8R8G8B8" in source_match
assert "D3DKMDT_CB_SCRGB" in source_match
assert "D3DKMDT_CB_SRGB" in source_match
assert "D3DKMDT_CB_UNINITIALIZED" in source_match
assert "Mode->Id" not in source_match
assert "Preference" not in source_match
source_match_compact = re.sub(r"\s+", " ", source_match)
assert re.search(
    r"\(Format->PixelFormat == D3DDDIFMT_A8R8G8B8 \|\| "
    r"Format->PixelFormat == D3DDDIFMT_X8R8G8B8\) && "
    r"\(Format->ColorBasis == D3DKMDT_CB_SCRGB \|\| "
    r"Format->ColorBasis == D3DKMDT_CB_SRGB \|\| "
    r"Format->ColorBasis == D3DKMDT_CB_UNINITIALIZED\)",
    source_match_compact,
)

# WDDM2 rejects a driver-created NOTSPECIFIED timing at pfnAddMode, but DMM may
# own that fixed-panel constraint already.  Match it so the existing set is
# preserved; the add helper remains fully specified.
assert "AppleDisplayFillSignalInfo(Device" in target_match
assert "AppleDisplayFillNotSpecifiedSignalInfo" in target_match
assert "Mode->Id" not in target_match
assert "Preference" not in target_match
assert "AppleDisplayFillNotSpecifiedSignalInfo" not in target_add

# Diagnostic census is observational only.  The match result is computed by
# the same production predicate before recording, and that boolean alone still
# controls NeedsRebuild.  Commit continues to use the unchanged predicates.
assert source_needs_rebuild.index("Matches = AppleDisplaySourceModeMatches") < (
    source_needs_rebuild.index("AppleDisplayRecordSourceModeCensus")
)
assert source_needs_rebuild.index("AppleDisplayRecordSourceModeCensus") < (
    source_needs_rebuild.index("if (!Matches)")
)
assert target_needs_rebuild.index("Matches = AppleDisplayTargetModeMatches") < (
    target_needs_rebuild.index("AppleDisplayRecordTargetModeCensus")
)
assert target_needs_rebuild.index("AppleDisplayRecordTargetModeCensus") < (
    target_needs_rebuild.index("if (!Matches)")
)
assert "NeedsRebuild" not in source_record
assert "NeedsRebuild" not in target_record
assert "AppleDisplaySourceModeMatches(Device, PinnedSourceMode)" in commit
assert "AppleDisplayTargetModeMatches(Device, PinnedTargetMode)" in commit

for source_field in (
    "Mode->Type",
    "PrimSurfSize.cx",
    "PrimSurfSize.cy",
    "VisibleRegionSize.cx",
    "VisibleRegionSize.cy",
    "Format->Stride",
    "Format->PixelFormat",
    "Format->ColorBasis",
    "Format->PixelValueAccessMode",
):
    assert source_field in source_pack
for target_field in (
    "VideoStandard",
    "TotalSize.cx",
    "TotalSize.cy",
    "ActiveSize.cx",
    "ActiveSize.cy",
    "VSyncFreq.Numerator",
    "VSyncFreq.Denominator",
    "HSyncFreq.Numerator",
    "HSyncFreq.Denominator",
    "PixelRate",
    "AdditionalSignalInfo.ScanLineOrdering",
    "AdditionalSignalInfo.VSyncFreqDivider",
    "AdditionalSignalInfo.Reserved",
):
    assert target_field in target_pack

# Both driver-created paths consume the same source helper, while target and
# monitor publication share one byte-identical video-signal constructor.
assert "AppleDisplayAddSourceModes(Device" in recommend
assert "AppleDisplayAddSourceModes(Device" in enum_cofunc
assert "AppleDisplayFillSignalInfo(Device" in target_add
assert "AppleDisplayFillSignalInfo(Device" in monitor
assert "if (!Device->ActiveFixed120Enabled)" in monitor
assert 'L"AgxDiagMonitorAddSkipped", 1u' in monitor
assert monitor.index("if (!Device->ActiveFixed120Enabled)") < monitor.index(
    "pfnCreateNewModeInfo"
)
assert "AppleDisplayDiagCensusMonitorModes(" in monitor

# A stable cofunctional VidPN must be read-only.  Calling
# pfnUpdatePathSupportInfo with byte-identical support still mutates the VidPN
# and restarts BML; .268 measured 572 such writes in 718 successful pivots.
assert "BOOLEAN SupportFieldsChanged = FALSE;" in enum_cofunc
assert enum_cofunc.count("SupportFieldsChanged = TRUE;") == 2
assert "Diagnostics->LastScalingSupportAfter !=" in enum_cofunc
assert "Diagnostics->LastScalingSupportBefore" in enum_cofunc
assert "Diagnostics->LastRotationSupportAfter !=" in enum_cofunc
assert "Diagnostics->LastRotationSupportBefore" in enum_cofunc
assert "if (SupportFieldsChanged && !Device->PathEverLive)" in enum_cofunc
assert "SupportFieldsDetermined" not in enum_cofunc

# An unpinned constraint is not necessarily empty.  Preserve a nonempty set
# when every member is already cofunctional; only an empty/foreign set may
# reach create/add/assign.  This keeps a DMM-narrowed source subset stable and
# prevents fresh source/target mode identities on every five-pivot round.
assert "pfnAcquireFirstModeInfo" in source_needs_rebuild
assert "pfnAcquireNextModeInfo" in source_needs_rebuild
assert "AppleDisplaySourceModeMatches" in source_needs_rebuild
assert "pfnAcquireFirstModeInfo" in target_needs_rebuild
assert "pfnAcquireNextModeInfo" in target_needs_rebuild
assert "AppleDisplayTargetModeMatches" in target_needs_rebuild
assert enum_cofunc.count("AppleDisplaySourceModeSetNeedsRebuild(") == 1
assert enum_cofunc.count("AppleDisplayTargetModeSetNeedsRebuild(") == 1
assert enum_cofunc.index("AppleDisplaySourceModeSetNeedsRebuild(") < (
    enum_cofunc.index("pfnCreateNewSourceModeSet(")
)
assert enum_cofunc.index("AppleDisplayTargetModeSetNeedsRebuild(") < (
    enum_cofunc.index("pfnCreateNewTargetModeSet(")
)
assert "if (!NeedsRebuild)" in enum_cofunc

print("AppleDisplay VidPN cofunctional mode-set contract passed")
