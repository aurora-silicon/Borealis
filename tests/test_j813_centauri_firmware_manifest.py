# SPDX-License-Identifier: MIT
"""Contracts for the J813 Centauri (Apple t2026) firmware container parser.

MEASURED 2026-08-12. J813 does not carry a Broadcom radio; its Wi-Fi/Bluetooth
part is an Apple design the ADT names `centauri`. All 34 `Wireless1,*`
components in the j813ap build identity resolve to one payload,
`Firmware/t2026macG1/Release/ftab.bin`, and the whole firmware story for this
machine is therefore that one FTAB container.

These are contracts on tools/extract-j813-centauri-firmware.py, and they exist
for two reasons:

  1. The FTAB header size is not self-describing. The parser derives payload
     start as 0x30 + 16 * count and asserts it equals the first entry's offset.
     If Apple changes the header, that assertion must fail loudly rather than
     silently slice the wrong bytes -- a wrong slice would produce plausible
     hashes for the wrong data, which is the worst failure mode here.

  2. The nested `2ftb` container's offset/size fields are CHIP-SIDE load
     addresses, not file offsets. Reading them as file offsets is the obvious
     mistake, so the parser reports them as load_address/region_size and these
     tests pin that naming.

The tests run without the IPSW or any firmware bytes: they build synthetic
containers in memory. Two tests additionally check the real payload and are
skipped when it has not been extracted, so CI stays green on a machine that
has never seen the IPSW. Apple firmware bytes never enter the repository.
"""

from __future__ import annotations

import importlib.util
import json
import pathlib
import struct
import sys

import pytest


REPO = pathlib.Path(__file__).resolve().parent.parent
TOOL = REPO / "tools" / "extract-j813-centauri-firmware.py"
REAL_FTAB = REPO / "build" / "j813-centauri" / "Firmware" / "t2026macG1" / "Release" / "ftab.bin"

# Pinned from the J813 IPSW (macOS 26.6.1 / 25G76), j813ap identity.
PINNED_SHA256 = "97b6ad3fd20772f1193319957e5a10a4fd469e4921c2061abaacd8c7d90ce1f4"
PINNED_BYTES = 34108536
PINNED_ENTRY_COUNT = 81
PINNED_LOAD_MAP_REGIONS = 34


def load_tool():
    spec = importlib.util.spec_from_file_location("centauri_ftab", TOOL)
    assert spec and spec.loader, f"cannot load {TOOL}"
    module = importlib.util.module_from_spec(spec)
    sys.modules["centauri_ftab"] = module
    spec.loader.exec_module(module)
    return module


ftab = load_tool()


def build_ftab(entries, owner=b"rkos", magic=b"ftab", header_size=0x30):
    """Assemble a minimal but structurally valid FTAB.

    `entries` is a list of (tag, payload). Offsets are computed so payload data
    begins immediately after the directory, which is the invariant the parser
    asserts.
    """
    count = len(entries)
    directory_end = header_size + count * 0x10
    blob = bytearray(header_size)
    struct.pack_into("<I", blob, 0x00, 0x19006000)
    struct.pack_into("<I", blob, 0x04, 1)
    blob[0x20:0x24] = owner
    blob[0x24:0x28] = magic
    struct.pack_into("<I", blob, 0x28, count)

    directory = bytearray()
    payloads = bytearray()
    offset = directory_end
    for tag, payload in entries:
        directory += struct.pack("<4sIII", tag, offset, len(payload), 0)
        payloads += payload
        offset += len(payload)
    return bytes(blob + directory + payloads)


def write(tmp_path, blob, name="ftab.bin"):
    path = tmp_path / name
    path.write_bytes(blob)
    return path


# --- structural contracts -------------------------------------------------


def test_parses_a_well_formed_container(tmp_path):
    blob = build_ftab([(b"rkos", b"\xaa" * 64), (b"acib", b"\xbb" * 32)])
    manifest = ftab.parse(write(tmp_path, blob))

    assert manifest["container"]["entry_count"] == 2
    assert manifest["container"]["owner_tag"] == "rkos"
    assert [e["tag"] for e in manifest["entries"]] == ["rkos", "acib"]
    assert manifest["entries"][0]["size"] == 64
    assert manifest["entries"][1]["offset"] == 0x30 + 2 * 0x10 + 64


def test_rejects_a_bad_magic(tmp_path):
    blob = build_ftab([(b"rkos", b"\x00" * 16)], magic=b"XXXX")
    with pytest.raises(ftab.FtabError, match="expected"):
        ftab.parse(write(tmp_path, blob))


def test_rejects_an_entry_running_past_end_of_file(tmp_path):
    blob = bytearray(build_ftab([(b"rkos", b"\x00" * 16)]))
    # Enlarge the single entry's size field so it overruns.
    struct.pack_into("<I", blob, 0x30 + 8, 0x10000)
    with pytest.raises(ftab.FtabError, match="past end of file"):
        ftab.parse(write(tmp_path, bytes(blob)))


def test_rejects_a_directory_longer_than_the_file(tmp_path):
    blob = bytearray(build_ftab([(b"rkos", b"\x00" * 16)]))
    struct.pack_into("<I", blob, 0x28, 0x10000)
    with pytest.raises(ftab.FtabError, match="runs past end of file"):
        ftab.parse(write(tmp_path, bytes(blob)))


def test_rejects_a_header_size_change(tmp_path):
    """The load-bearing invariant: payloads start right after the directory.

    If Apple grows the header, the first payload no longer lands where the
    parser predicts, and it must refuse rather than slice the wrong bytes.
    """
    blob = build_ftab([(b"rkos", b"\x00" * 16)], header_size=0x40)
    with pytest.raises(ftab.FtabError, match="expected the directory to end"):
        ftab.parse(write(tmp_path, blob))


# --- tag description contracts --------------------------------------------


def test_known_tags_are_described_and_unknown_ones_are_named_as_unknown():
    assert "RTKit OS" in ftab.describe_tag("rkos")
    assert "Bluetooth" in ftab.describe_tag("acib")
    # Indexed families resolve through TAG_FAMILIES, not a per-tag entry.
    assert "regulatory power table" in ftab.describe_tag("P017")
    assert ftab.describe_tag("P017") == ftab.describe_tag("P002")
    # A gap must stay named, never guessed.
    assert ftab.describe_tag("zzzz").startswith("UNKNOWN")


def test_family_prefix_alone_does_not_match_a_non_indexed_tag():
    """`Pxyz` is not a power table; only `P` + digits is."""
    assert ftab.describe_tag("Pabc").startswith("UNKNOWN")


# --- nested load map ------------------------------------------------------


def test_load_map_reports_chip_side_addresses_not_file_offsets(tmp_path):
    nested = build_ftab([])
    nested = bytearray(nested)
    # Hand-build two regions whose "offsets" are far past the file end: they
    # are chip-side addresses, so the parser must not range-check them.
    struct.pack_into("<I", nested, 0x28, 2)
    nested += struct.pack("<4sIII", b"msww", 0x280, 0x200000, 0)
    nested += struct.pack("<4sIII", b"mswb", 0x200300, 0x180000, 0)

    outer = build_ftab([(b"2ftb", bytes(nested))])
    manifest = ftab.parse(write(tmp_path, outer))

    regions = manifest["load_map"]
    assert regions is not None
    assert [r["tag"] for r in regions] == ["msww", "mswb"]
    assert regions[0]["load_address"] == 0x280
    assert regions[0]["region_size"] == 0x200000
    # The distinction that keeps a reader honest.
    assert "offset" not in regions[0]
    assert "size" not in regions[0]


def test_build_banner_is_lifted_from_bver(tmp_path):
    banner = b"256.2708120003000000.4385|25.6.0.0|date:2026 7 11|chip_revision_b0\x00"
    blob = build_ftab([(b"bver", banner)])
    manifest = ftab.parse(write(tmp_path, blob))
    assert manifest["build_banner"].endswith("chip_revision_b0")


def test_manifest_is_json_serialisable(tmp_path):
    blob = build_ftab([(b"rkos", b"\x01" * 8), (b"bver", b"1.0\x00")])
    json.dumps(ftab.parse(write(tmp_path, blob)))


# --- the real payload, when it has been extracted -------------------------


needs_payload = pytest.mark.skipif(
    not REAL_FTAB.is_file(),
    reason=(
        "J813 Centauri FTAB not extracted; run "
        "tools/extract-j813-centauri-firmware.py extract"
    ),
)


@needs_payload
def test_real_payload_matches_the_pinned_identity():
    manifest = ftab.parse(REAL_FTAB)
    container = manifest["container"]
    assert container["sha256"] == PINNED_SHA256
    assert container["bytes"] == PINNED_BYTES
    assert container["entry_count"] == PINNED_ENTRY_COUNT
    assert container["matches_pinned_payload"] is True


@needs_payload
def test_real_payload_carries_the_expected_firmware_images():
    manifest = ftab.parse(REAL_FTAB)
    tags = {entry["tag"] for entry in manifest["entries"]}
    # The images a driver would actually have to load.
    for required in ("rkos", "aciw", "acib", "bver", "2ftb", "_wfa"):
        assert required in tags, f"{required} missing from the FTAB"
    assert len(manifest["load_map"]) == PINNED_LOAD_MAP_REGIONS
    assert manifest["build_banner"].endswith("chip_revision_b0")
