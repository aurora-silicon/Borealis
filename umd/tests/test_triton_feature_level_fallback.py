#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin Triton's D3D11.1 negotiation and DXVK 11.0 fallback contracts."""

from pathlib import Path


SOURCE = (Path(__file__).resolve().parents[1] / "vendor/triton/tritonDDI.c").read_text()


def main() -> None:
    versions_start = SOURCE.index("static const UINT64 kSupportedVersions[]")
    versions_end = SOURCE.index("};", versions_start)
    versions = SOURCE[versions_start:versions_end]
    assert versions.index("D3D11_1_DDI_SUPPORTED") < versions.index(
        "D3D11_0_DDI_SUPPORTED"
    )

    get_versions_end = SOURCE.index(
        "static HRESULT APIENTRY tritonGetCaps", versions_end
    )
    get_versions = SOURCE[versions_start:get_versions_end]
    short_buffer = get_versions.index("if (*puEntries < kCount)")
    report_required = get_versions.index("*puEntries = kCount;", short_buffer)
    fail_closed = get_versions.index("return E_OUTOFMEMORY;", report_required)
    copy_entries = get_versions.index(
        "pSupportedDDIInterfaceVersions[i] = kSupportedVersions[i];",
        fail_closed,
    )
    assert short_buffer < report_required < fail_closed < copy_entries
    assert "const UINT32 toCopy" not in get_versions

    start = SOURCE.index("case D3D11_1DDI_3DPIPELINELEVEL_11_1:")
    end = SOURCE.index("default:", start)
    block = SOURCE[start:end]
    ordered = [
        "requestedLevels[0] = D3D_FEATURE_LEVEL_11_1;",
        "requestedLevels[1] = D3D_FEATURE_LEVEL_11_0;",
        "requestedLevels[2] = D3D_FEATURE_LEVEL_10_1;",
        "requestedLevels[3] = D3D_FEATURE_LEVEL_10_0;",
        "requestedLevelCount = 4;",
    ]
    positions = [block.index(token) for token in ordered]
    assert positions == sorted(positions)
    assert "requestedLevels, requestedLevelCount" in SOURCE
    assert "&requested, 1" not in SOURCE
    print("triton-d3d11-negotiation-and-feature-level-fallback: OK")


if __name__ == "__main__":
    main()
