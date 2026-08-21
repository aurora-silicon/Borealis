#!/usr/bin/env python3
"""Static contract for Triton's zero-capability D3D11 video subdevice."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DDI = (ROOT / "vendor/triton/tritonDDI.c").read_text(encoding="utf-8")
VIDEO = (ROOT / "vendor/triton/tritonVideo.c").read_text(encoding="utf-8")
BUILD = (ROOT / "build-macos.sh").read_text(encoding="utf-8")


def require(fragment: str, source: str, message: str) -> None:
    if fragment not in source:
        raise AssertionError(message)


require(
    "*pArgs->ppfnRetrieveSubObject = tritonRetrieveSubObject;",
    DDI,
    "CreateDevice must publish the D3D11 subobject callback",
)
require(
    "case D3D11_1DDI_VIDEO_FUNCTIONS:",
    VIDEO,
    "D3D11.1 video retrieval is missing",
)
require(
    "case D3DWDDM2_0DDI_VIDEO_FUNCTIONS:",
    VIDEO,
    "WDDM 2.0 video retrieval is missing",
)
require(
    "case D3DWDDM2_1DDI_VIDEO_FUNCTIONS:",
    VIDEO,
    "WDDM 2.1 video retrieval is missing",
)
require(
    "funcs->pfnGetVideoDecoderProfileCount = tritonVideoGetDecoderProfileCount;",
    VIDEO,
    "decoder discovery must be callable",
)
require("*count = 0;", VIDEO, "video decoder/profile counts must be zero")
require(
    "funcs->pfnCreateVideoProcessorEnum = tritonVideoCreateProcessorEnum;",
    VIDEO,
    "zero-capability processor enumeration must still be constructible",
)
require(
    "funcs->pfnCheckVideoProcessorFormat = tritonVideoCheckProcessorFormat;",
    VIDEO,
    "processor format checks must be callable",
)
require(
    "conversion->Supported = FALSE;",
    VIDEO,
    "WDDM 2.0 format conversion must fail closed",
)
require(
    "D3DWDDM2_0DDI_VIDEO_DECODER_CAP_UNSUPPORTED",
    VIDEO,
    "decoder capability query must report explicit unsupported",
)
require(
    '"$port/vendor/triton/tritonVideo.c"',
    BUILD,
    "the shipping Triton DLL must compile the video subobject",
)

print("triton video subobject contract: PASS")
