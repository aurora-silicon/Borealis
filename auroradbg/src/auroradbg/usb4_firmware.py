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

    blobs: list[bytes] = []
    with path.open("rb") as handle:
        for expected in TYPE5_BLOBS:
            handle.seek(expected.offset)
            payload = handle.read(expected.size)
            digest = hashlib.sha256(payload).hexdigest()
            if len(payload) != expected.size or digest != expected.sha256:
                raise RuntimeError(
                    f"USB4 BootKC {expected.name} mismatch at {expected.offset:#x}: "
                    f"expected {expected.size:#x}/{expected.sha256}, "
                    f"got {len(payload):#x}/{digest}"
                )
            blobs.append(payload)

    bundle = _build_bundle(tuple(blobs))
    return bundle, {
        "bootkc": str(path),
        "bootkc_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        "bundle_sha256": hashlib.sha256(bundle).hexdigest(),
        "bundle_size": len(bundle),
    }
