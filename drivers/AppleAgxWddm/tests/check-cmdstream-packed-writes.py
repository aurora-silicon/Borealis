#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin compiler-proof little-endian stores for packed AGX firmware records."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
CMDSTREAM = ROOT.parent / "AppleAgxGpu" / "cores" / "agx-cmdstream-core"
BUILD = (ROOT / "build-macos.sh").read_text(encoding="utf-8")
RUNNER = (ROOT / "tests" / "run-host-tests.sh").read_text(encoding="utf-8")
SOURCES = (
    "agx_cmdstream.c",
    "agx_compute_work.c",
    "agx_render_work.c",
    "agx_buffer_backing.c",
    "agx_queue_backing.c",
    "agx_notifier_threshold.c",
    "agx_submission_materialize.c",
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"cmdstream-packed-writes: FAIL: {message}")


for name in SOURCES:
    source = (CMDSTREAM / name).read_text(encoding="utf-8")
    match = re.search(
        r"static void put_u64le\([^)]*\)\s*\{(?P<body>.*?)\n\}",
        source,
        re.S,
    )
    require(match is not None, f"{name} has no inspectable put_u64le")
    body = match.group("body")
    require(
        "volatile uint8_t *bytes = p;" in body,
        f"{name} writer is not compiler-proof volatile-byte output",
    )
    for offset in range(8):
        require(
            f"bytes[{offset}] =" in body,
            f"{name} writer does not publish byte {offset}",
        )
    require(
        "put_u32le(" not in body and "for (" not in body,
        f"{name} writer may be folded back into a wide unaligned store",
    )

materialize = (CMDSTREAM / "agx_submission_materialize.c").read_text(
    encoding="utf-8"
)
require(
    "put_u64le(raw + 0x3c, resources->buffer_stats_dva);" in materialize,
    "the exact packed scene.stats fault site drifted",
)
require(
    "zero_packed_bytes(raw, NTASI_AGX_G14X_SCENE_SIZE);" in materialize
    and "memset(raw, 0, NTASI_AGX_G14X_SCENE_SIZE);" not in materialize,
    "packed scene zeroing can still fold into an unaligned SIMD store",
)
render = (CMDSTREAM / "agx_render_work.c").read_text(encoding="utf-8")
init_buffer = render[render.index("int ntasi_agx_g14x_init_buffer_init(") :]
require(
    "volatile uint8_t *bytes;" in init_buffer
    and "bytes = output.data;" in init_buffer
    and "bytes[i] = 0;" in init_buffer
    and "memset(output.data" not in init_buffer,
    "packed init-buffer zeroing can still fold into unaligned wide stores",
)
for name in SOURCES:
    obj = name.removesuffix(".c") + ".obj"
    require(obj in BUILD, f"compiled ARM64 gate omits {obj}")
for token in (
    "/clang:-mstrict-align",
    "packed-u64-store-codegen: OK",
    "STATUS_DATATYPE_MISALIGNMENT",
    "int(match.group(1), 0) % 8 != 0",
    'symbol.group(1) == "scene_build"',
    '"[sp" not in line',
    r"(?:str|stur|stp)\s+q[0-9]+",
    r"\bstur\s+q[0-9]+",
):
    require(token in BUILD, f"compiled ARM64 gate misses {token}")
require(
    'python3 "$root/tests/check-cmdstream-packed-writes.py"' in RUNNER,
    "host aggregate does not run this gate",
)

print("cmdstream-packed-writes: OK (7 volatile-byte writers + ARM64 gate)")
