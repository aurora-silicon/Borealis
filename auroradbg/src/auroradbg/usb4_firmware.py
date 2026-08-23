# Copyright (c) 2026 Aurora Silicon

"""Validated external Apple ACIO Type5 firmware bundle construction."""
from __future__ import annotations

import hashlib
import struct
from dataclasses import dataclass
from pathlib import Path


BUNDLE_MAGIC = 0x354F4943  # "CIO5" in m1n1's little-endian ABI
BUNDLE_VERSION = 1
HEADER_SIZE = 16 + 4 * 16


@dataclass(frozen=True, slots=True)
class FirmwareBlob:
    name: str
    offset: int
    size: int
    sha256: str


# Pinned to the locally audited AppleThunderboltNHI fileset.  The payload is
# never stored in this repository or in a built m1n1 artifact.
#
# IDENTITY IS THE SHA-256, NOT THE OFFSET.  The four Type5 ACIO/TMU firmware
# blobs were verified byte-identical, and each uniquely present, in BOTH a
# RELEASE_ARM64_T6050 BootKC and the RELEASE_ARM64_T6020 restore kernelcache
# for the J414s target, with an identical relative layout
# (0x0, 0x22c00, 0x24560, 0x26b20).  Only the absolute file offsets move.
#
# That matters: the offsets below are T6050's.  Applying them to a T6020
# image reads the wrong bytes and fails the digest check, which would look
# like "wrong firmware" when it is really "wrong layout".  KNOWN_LAYOUTS
# records both, and a content search backs them up, so the extractor is
# generation-agnostic while remaining pinned to exact digests.
TYPE5_BLOBS = (
    FirmwareBlob(
        "acio_text", 0x73D568, 0x22C00,
        "ea90f27df853d1fe7b87cf6fe5e63e0a1e8b77686221ae3eb6615ce6a6937e51",
    ),
    FirmwareBlob(
        "acio_data", 0x760168, 0x1960,
        "201c723c3bee104a82e5a3d9f53e566148c2dfff953dfdb6c55c8fb74f3d843a",
    ),
    FirmwareBlob(
        "tmu_text", 0x761AC8, 0x25C0,
        "e4713fb82e845fe1eb25fd0ea809c09331ecccf108e208c44872102c8750ae28",
    ),
    FirmwareBlob(
        "tmu_data", 0x764088, 0xA0,
        "ad7ea7c81cfba12bb3b1148829b76b18b04be5c567853e7c756d547ae1af7bb2",
    ),
)


# Base offset of acio_text per known image; the other three follow the fixed
# relative layout.  Verified on both generations.
KNOWN_LAYOUTS = {
    "t6050-bootkc": 0x73D568,
    "t6020-restore": 0x7C1508,
}
RELATIVE_LAYOUT = (0x0, 0x22C00, 0x24560, 0x26B20)


def _blobs_at(image: bytes, base: int) -> list[bytes] | None:
    """Return the four blobs if every digest matches at this base, else None."""
    out: list[bytes] = []
    for expected, delta in zip(TYPE5_BLOBS, RELATIVE_LAYOUT, strict=True):
        start = base + delta
        payload = image[start:start + expected.size]
        if len(payload) != expected.size:
            return None
        if hashlib.sha256(payload).hexdigest() != expected.sha256:
            return None
        out.append(payload)
    return out


def crc32c(data: bytes) -> int:
    value = 0xFFFFFFFF
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
    return value ^ 0xFFFFFFFF


def _build_bundle(blobs: tuple[bytes, ...]) -> bytes:
    if len(blobs) != len(TYPE5_BLOBS):
        raise ValueError("Type5 firmware bundle requires exactly four blobs")
    total = HEADER_SIZE + sum(len(blob) for blob in blobs)
    header = bytearray(struct.pack("<IIII", BUNDLE_MAGIC, BUNDLE_VERSION, total, HEADER_SIZE))
    cursor = HEADER_SIZE
    for blob, expected in zip(blobs, TYPE5_BLOBS, strict=True):
        if len(blob) != expected.size:
            raise ValueError(
                f"{expected.name}: expected {expected.size:#x} bytes, got {len(blob):#x}"
            )
        header.extend(struct.pack("<IIII", cursor, len(blob), crc32c(blob), 0))
        cursor += len(blob)
    if len(header) != HEADER_SIZE:
        raise AssertionError("Type5 firmware bundle header size drift")
    return bytes(header) + b"".join(blobs)


def extract_type5_bundle(bootkc: Path) -> tuple[bytes, dict[str, str | int]]:
    path = bootkc.expanduser().resolve()
    if not path.is_file():
        raise FileNotFoundError(f"USB4 BootKC does not exist: {path}")

    image = path.read_bytes()

    # 1. Known layouts first (cheap, exact).
    blobs = None
    layout = None
    for name, base in KNOWN_LAYOUTS.items():
        candidate = _blobs_at(image, base)
        if candidate is not None:
            blobs, layout = candidate, name
            break

    # 2. Fall back to a content search keyed on the first blob's digest. This
    #    is not weaker than an offset: identity is the SHA-256 either way, and
    #    every blob is re-verified by _blobs_at afterwards.
    if blobs is None:
        # Locate acio_text by scanning 16-byte-aligned candidates.
        head = TYPE5_BLOBS[0]
        step = 16
        limit = len(image) - head.size
        base = -1
        position = 0
        while position <= limit:
            if hashlib.sha256(image[position:position + head.size]).hexdigest() == head.sha256:
                base = position
                break
            position += step
        if base >= 0:
            blobs = _blobs_at(image, base)
            layout = f"content-search@{base:#x}"

    if blobs is None:
        raise RuntimeError(
            f"USB4 BootKC {path} does not contain the pinned Type5 firmware blobs. "
            f"Tried known layouts {sorted(KNOWN_LAYOUTS)} and a content search. "
            "Identity is the SHA-256 digest, so this means the image genuinely "
            "lacks this firmware, not that the offsets drifted."
        )

    bundle = _build_bundle(tuple(blobs))
    return bundle, {
        "bootkc": str(path),
        "bootkc_sha256": hashlib.sha256(image).hexdigest(),
        "bundle_sha256": hashlib.sha256(bundle).hexdigest(),
        "bundle_size": len(bundle),
        "layout": layout,
    }


# Ordered candidates for an unconfigured `usb4_bootkc`.  Existence only is
# checked here; the digests are enforced by extract_type5_bundle().
#
# Uncompressed images come first deliberately: a restore kernelcache must be
# decompressed before its blobs are readable, so it is a valid source but not
# a zero-setup one.
DEFAULT_BOOTKC_CANDIDATES = (
    Path("/Users/dj/Developer/Asahi/artifacts/106-t6050-sptm-m1n1-late-host-xnu-wdt-hold.kc"),
    Path("/Users/dj/Developer/Asahi/artifacts/107-t6050-sptm-first-ap-ml-io-wdt-hold.kc"),
)


def discover_bootkc() -> Path | None:
    """First existing candidate BootKC, or None.

    Exists so that an unset `usb4_bootkc` does not silently disable the
    firmware-load path.  The Type5 ACIO/TMU blobs are byte-identical across
    the T6050 and T6020 images, so any candidate that validates yields the
    same bundle.
    """
    for candidate in DEFAULT_BOOTKC_CANDIDATES:
        if candidate.is_file():
            return candidate
    return None
