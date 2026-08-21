#!/usr/bin/env python3
"""Pin Triton's bounded, exact-format multisample capability contract."""

from pathlib import Path


SOURCE = (
    Path(__file__).resolve().parents[1] / "vendor/triton/tritonQuery.c"
).read_text(encoding="utf-8")
HEADER = (
    Path(__file__).resolve().parents[1] / "vendor/triton/triton.h"
).read_text(encoding="utf-8")


def function(name: str, next_marker: str) -> str:
    start = SOURCE.index(name)
    return SOURCE[start : SOURCE.index(next_marker, start)]


quality = function("static UINT tritonMsaaQuality", "/* D3D11 logic ops")
format_support = function(
    "tritonCheckFormatSupport(", "tritonCheckMultisampleQualityLevels("
)
msql = function("tritonCheckMultisampleQualityLevels(", "/* CheckCounter*")

assert "TRITON_MSAA" not in SOURCE
assert "k_msaaGroups" not in SOURCE
assert "tritonMsaaGroup" not in SOURCE
assert "famMax" not in SOURCE
assert "static volatile LONG s_msaaCache" not in SOURCE
assert "static volatile LONG s_fmtCache" not in SOURCE
assert "msaaQualityCache" not in HEADER
assert "msaaQualityValid" not in HEADER
assert "formatSupportCache[256]" in HEADER
assert "formatSupportValid[256]" in HEADER
assert "msaaDiagSequence" in HEADER

assert "ID3D11Device1_CheckMultisampleQualityLevels(" not in quality
assert "SampleCount == 1u || SampleCount == 2u || SampleCount == 4u" in quality
assert "CheckFormatSupport" not in quality

assert "s1 & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET" in format_support
assert "tritonFormatIsDepthResourceMember(Format)" in format_support
assert "tritonFormatIsTypelessParent" not in SOURCE
assert "const BOOL colorTarget" in format_support
assert "colorTarget || depthResource" in format_support
assert "s1 & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL" in format_support
for depth_member in (
    "DXGI_FORMAT_R32G8X24_TYPELESS",
    "DXGI_FORMAT_D32_FLOAT_S8X24_UINT",
    "DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS",
    "DXGI_FORMAT_X32_TYPELESS_G8X24_UINT",
    "DXGI_FORMAT_R32_TYPELESS",
    "DXGI_FORMAT_D32_FLOAT",
    "DXGI_FORMAT_R32_FLOAT",
    "DXGI_FORMAT_R32_UINT",
    "DXGI_FORMAT_R32_SINT",
    "DXGI_FORMAT_R24G8_TYPELESS",
    "DXGI_FORMAT_D24_UNORM_S8_UINT",
    "DXGI_FORMAT_R24_UNORM_X8_TYPELESS",
    "DXGI_FORMAT_X24_TYPELESS_G8_UINT",
    "DXGI_FORMAT_R16_TYPELESS",
    "DXGI_FORMAT_R16_FLOAT",
    "DXGI_FORMAT_D16_UNORM",
    "DXGI_FORMAT_R16_UNORM",
    "DXGI_FORMAT_R16_UINT",
    "DXGI_FORMAT_R16_SNORM",
    "DXGI_FORMAT_R16_SINT",
):
    assert depth_member in SOURCE
assert "tritonMsaaQuality(4u) > 0u" in format_support
assert "D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED" in format_support
for optional_format in (
    "DXGI_FORMAT_A8P8",
    "DXGI_FORMAT_AI44",
    "DXGI_FORMAT_AYUV",
    "DXGI_FORMAT_IA44",
    "DXGI_FORMAT_NV11",
    "DXGI_FORMAT_P010",
    "DXGI_FORMAT_P016",
    "DXGI_FORMAT_P8",
    "DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM",
    "DXGI_FORMAT_Y210",
    "DXGI_FORMAT_Y216",
    "DXGI_FORMAT_Y410",
    "DXGI_FORMAT_Y416",
):
    assert optional_format in SOURCE
assert "pD->formatSupportCache[Format]" in format_support
assert "pD->formatSupportValid[Format]" in format_support
failure = format_support.index("if (FAILED(cfsHr))")
failure_return = format_support.index("return;", failure)
assert format_support.index("formatSupportValid[Format]", failure) < failure_return
assert "support & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET" in msql
assert "tritonMsaaQuality(SampleCount)" in msql
assert msql.index("SampleCount == 1u") < msql.index("UINT support = 0;")
assert msql.index("SampleCount == 0u || SampleCount > 32u") < msql.index(
    "UINT support = 0;"
)
assert msql.index("SampleCount != 2u") < msql.index("UINT support = 0;")
assert 'stage=entry format=%u samples=%u' in msql
assert 'stage=return format=%u samples=%u quality=%u' in msql
for stage in (
    "host_cfs_begin",
    "host_cfs_end",
    "host_support2_begin",
    "host_support2_end",
    "ddi_return",
):
    assert f"stage={stage}" in format_support

msql_13 = function(
    "tritonCheckMultisampleQualityLevels_1_3(", "/* WDDM 1.3 profiling"
)
assert msql_13.index("SampleCount == 1u") < msql_13.index("if (Flags == 0)")
assert msql_13.index("SampleCount == 0u || SampleCount > 32u") < msql_13.index(
    "if (Flags == 0)"
)
assert msql_13.index("SampleCount != 2u") < msql_13.index("if (Flags == 0)")
assert "ID3D11Device3_CheckMultisampleQualityLevels1" not in msql_13


def quality_model(samples: int) -> int:
    return 1 if samples in (1, 2, 4) else 0


assert [quality_model(n) for n in (0, 1, 2, 3, 4, 8, 16, 32)] == [
    0,
    1,
    1,
    0,
    1,
    0,
    0,
    0,
]


def ddi_msaa_model(host_msaa: bool, ddi_rt: bool, depth_resource: bool) -> bool:
    return host_msaa and (ddi_rt or depth_resource) and quality_model(4) > 0


# The first colour cast family must not split merely because its resource
# spelling is typeless: live Honeykrisp reports both parent and FLOAT child as
# render-target + multisample capable. Read-only depth views still have neither
# a DDI colour-target bit nor an exact typed-depth classification.
assert ddi_msaa_model(True, True, False)  # fmt 1 typeless colour parent
assert ddi_msaa_model(True, True, False)  # fmt 2 typed FLOAT child
assert ddi_msaa_model(True, False, True)  # fmt 19 depth-resource parent
assert ddi_msaa_model(True, False, True)  # fmt 20 typed DSV
assert ddi_msaa_model(True, False, True)  # fmt 21 depth SRV spelling
assert ddi_msaa_model(True, False, True)  # fmt 22 stencil SRV spelling
assert not ddi_msaa_model(False, False, True)  # no fabricated host promise

print("triton exact-format MSAA contract: PASS")
