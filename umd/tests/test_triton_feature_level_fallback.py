#!/usr/bin/env python3
"""Pin the system-runtime D3D11.1 -> DXVK 11.0 fallback contract."""

from pathlib import Path


SOURCE = (Path(__file__).resolve().parents[1] / "vendor/triton/tritonDDI.c").read_text()


def main() -> None:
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
    print("triton-feature-level-fallback: OK")


if __name__ == "__main__":
    main()
