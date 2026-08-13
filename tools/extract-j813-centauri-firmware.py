#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Extract and describe the J813 (M5 Air) Centauri wireless firmware container.

J813 does not carry a Broadcom radio.  Its Wi-Fi/Bluetooth part is an
Apple-designed combo device that the J813 ADT names `centauri` (three PCIe
functions: `centauri-control`, `centauri-alpha` = Wi-Fi, `centauri-beta` =
Bluetooth) and whose silicon part number is `t2026`.  The IPSW BuildManifest
resolves all 34 `Wireless1,*` components for the j813ap identity to a single
payload, `Firmware/t2026macG1/Release/ftab.bin` -- an Apple FTAB container.

This tool is the Centauri counterpart to tools/stage-j414s-wireless-firmware.py
and keeps the same policy:

  extract   Pull the FTAB out of the IPSW zip (a direct zip entry -- no DMG
            mount, no full restore expansion) into a gitignored build
            directory.

  parse     Decode the FTAB directory and emit a hash manifest describing every
            sub-image: tag, offset, size, SHA-256.

  manifest  extract + parse in one step.

Apple firmware bytes stay under build/ (which is gitignored); only tags, sizes
and hashes are ever printed or written to the manifest.  Nothing here decrypts,
re-signs or redistributes firmware -- it describes a container so a driver can
later be written against it.

FTAB layout, MEASURED from the J813 payload (SHA-256 pinned below):

    0x00  u32     version-ish word (0x19006000 on this payload)
    0x04  u32     1
    0x08  16 B    zero
    0x20  char[4] owner tag, "rkos"
    0x24  char[4] magic, "ftab"
    0x28  u32     entry count
    0x2c  u32     zero
    0x30  entry[] 16 bytes each: char tag[4]; u32 offset; u32 size; u32 pad

The first entry's offset equals 0x30 + 16 * count, i.e. the directory is
immediately followed by the payloads, which is the invariant this parser
asserts rather than assumes.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import sys
import zipfile


TARGET = "J813"
COMPATIBLE = "apple,j813"
CHIPSET = "t2026"
FIRMWARE_VARIANT = "t2026macG1"
IPSW_MEMBER = f"Firmware/{FIRMWARE_VARIANT}/Release/ftab.bin"
MANIFEST_SCHEMA_VERSION = 1

# The three PCIe functions, from the J813 ADT and the macOS dext IOPCIMatch
# values.  Recorded here so the manifest is self-describing.
PCI = {
    "control": ["106b:1900", "106b:1901"],
    "alpha_wifi": ["106b:1902"],
    "beta_bluetooth": ["106b:1903", "106b:1181"],
}

FTAB_HEADER_SIZE = 0x30
FTAB_ENTRY_SIZE = 0x10
FTAB_MAGIC_OFFSET = 0x24
FTAB_MAGIC = b"ftab"
FTAB_OWNER_OFFSET = 0x20
FTAB_COUNT_OFFSET = 0x28

# SHA-256 of the FTAB this parser was written against.  A mismatch is not an
# error -- Apple ships a new payload every build -- but it is reported, so a
# reader knows whether the layout notes above were verified against the bytes
# in hand.
PINNED_FTAB_SHA256 = (
    "97b6ad3fd20772f1193319957e5a10a4fd469e4921c2061abaacd8c7d90ce1f4"
)
PINNED_FTAB_SOURCE = "UniversalMac_26.6.1_25G76_Restore.ipsw (j813ap)"

# Four-character sub-image tags.  Entries marked (correlated) were matched to a
# `Wireless1,*` component name in the IPSW BuildManifest for j813ap; entries
# marked (measured) were identified by inspecting the payload bytes -- an
# embedded identity string, a recognised magic, or a parseable structure.
# Anything still unidentified is labelled UNKNOWN rather than guessed: naming a
# gap keeps it named.
TAG_NOTES = {
    "rkos": "RTKit OS -- the Centauri coprocessor's operating system image",
    "rkol": "RTKit OS, LPEM (low-power engine) variant",
    "aciw": "ACI Wi-Fi -- the Wi-Fi side of the Apple Converged IPC firmware",
    "acib": "ACI Bluetooth -- the Bluetooth side of the same",
    "acim": "ACI Bluetooth, manufacturing variant",
    "awma": "ACI Wi-Fi Tx, manufacturing variant",
    "aciy": "ACI Bluetooth, LPEM variant",
    "w2lp": "Wi-Fi 2 GHz lower-MAC PHY",
    "w5lp": "Wi-Fi 5 GHz lower-MAC PHY",
    "w2lm": "Wi-Fi 2 GHz lower MAC, manufacturing variant",
    "w5lm": "Wi-Fi 5 GHz lower MAC, manufacturing variant",
    "w2pp": "Wi-Fi 2 GHz PHY",
    "w5pp": "Wi-Fi 5 GHz PHY",
    "w2pm": "Wi-Fi 2 GHz PHY, manufacturing variant",
    "w5pm": "Wi-Fi 5 GHz PHY, manufacturing variant",
    "w2pt": "Wi-Fi 2 GHz PHY trim",
    "w5pt": "Wi-Fi 5 GHz PHY trim",
    "wftp": "Wi-Fi Tx PHY",
    "wfrp": "Wi-Fi Rx PHY",
    "wftm": "Wi-Fi Tx PHY, manufacturing variant",
    "wfrm": "Wi-Fi Rx PHY, manufacturing variant",
    "swfm": "Scan Wi-Fi, manufacturing variant",
    "scaw": "Scan Wi-Fi",
    "wrgd": "Wi-Fi regulatory data (WifiRegData)",
    "phyb": "Bluetooth PHY",
    "pbtm": "Bluetooth PHY, manufacturing variant",
    "pbtt": "Bluetooth PHY trim",
    "bt5p": "Bluetooth 5 GHz PHY",
    "bt5m": "Bluetooth 5 GHz PHY, manufacturing variant",
    "bt5t": "Bluetooth 5 GHz PHY trim",
    "btse": "Bluetooth secondary",
    "btsm": "Bluetooth secondary, manufacturing variant",
    "scab": "Scan Bluetooth",
    "sbtm": "Scan Bluetooth, manufacturing variant",
    "sbtl": "Scan Bluetooth, LPEM variant",
    "lpbt": "Bluetooth PHY, LPM variant",
    "pbtl": "Bluetooth PHY, LPEM variant (pairs with sbtl)",
    "crta": "Coexistence real-time arbiter (Wireless1,CoexRealTimeArbiter)",
    "wfrd": "Wi-Fi regulatory data index (Wireless1,WifiRegData); "
            "references the W0xx descriptors by tag",
    # (measured) -- identified from payload bytes, not from the BuildManifest.
    "bver": "(measured) ASCII build banner: firmware version, chip revision, "
            "build date",
    "ccaf": "(measured) 32-byte 'CCAF_' filler -- CCPU application firmware "
            "slot, unpopulated on this Mac payload",
    "2ftb": "(measured) nested FTAB: the chip-side load map -- one entry per "
            "image giving its target address and region size",
    "_osl": "(measured) nested FTAB holding the RTKit OS log format-string "
            "catalog, as consumed by CoProcBinaryLogger",
    "_wfa": "(measured) XML plist: Wi-Fi firmware assert/log symbol catalog "
            "(UMAC/LMAC2G/LMAC5G/PHY2G/PHY5G/RX/TX/SCAN -> file, function, "
            "line, format string)",
    "_wma": "(measured) same catalog for the manufacturing firmware",
}

# Tag families that vary only by index.  Kept separate from TAG_NOTES so the
# table stays readable and so an unexpected family member is still reported.
TAG_FAMILIES = {
    "P": "(measured) ACI regulatory power table -- payload carries magic "
         "0xcafecafe and the build tag ACIRegulatoryPowerTables-212.12",
    "R": "(measured) binary rate/regulatory table, no embedded identity string",
    "S": "(measured) __SRM_nn descriptor table",
    "C": "(measured) binary calibration table, no embedded identity string",
    "W": "(measured) 248-byte regulatory descriptor, indexed by wfrd",
}


def describe_tag(tag: str) -> str:
    """Best available description for a sub-image tag."""
    if tag in TAG_NOTES:
        return TAG_NOTES[tag]
    if len(tag) == 4 and tag[0] in TAG_FAMILIES and tag[1:].isdigit():
        return TAG_FAMILIES[tag[0]]
    return "UNKNOWN -- not correlated and not identified from its bytes"



class FtabError(RuntimeError):
    """The container did not match the layout this parser documents."""


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def extract(ipsw: pathlib.Path, out_dir: pathlib.Path) -> pathlib.Path:
    """Pull the FTAB out of the IPSW zip without expanding the restore."""
    destination = out_dir / "ftab.bin"
    out_dir.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(ipsw) as archive:
        try:
            info = archive.getinfo(IPSW_MEMBER)
        except KeyError:
            raise FtabError(
                f"{ipsw.name} has no member {IPSW_MEMBER}; this IPSW is "
                "probably not a J813/t2026 restore"
            ) from None
        with archive.open(info) as source, destination.open("wb") as sink:
            while True:
                chunk = source.read(1 << 20)
                if not chunk:
                    break
                sink.write(chunk)
    return destination


def parse_load_map(blob: bytes, offset: int) -> list[dict]:
    """Decode the nested `2ftb` FTAB: the chip-side image load map.

    Same directory encoding as the outer container, but the `offset`/`size`
    fields address the Centauri coprocessor's own memory, not this file.  They
    are reported as `load_address`/`region_size` to keep that distinction
    visible -- treating them as file offsets would read the wrong bytes.
    """
    magic = blob[offset + FTAB_MAGIC_OFFSET : offset + FTAB_MAGIC_OFFSET + 4]
    if magic != FTAB_MAGIC:
        raise FtabError(
            f"nested container at 0x{offset:x}: expected {FTAB_MAGIC!r}, "
            f"found {magic!r}"
        )
    (count,) = struct.unpack_from("<I", blob, offset + FTAB_COUNT_OFFSET)
    regions = []
    for index in range(count):
        base = offset + FTAB_HEADER_SIZE + index * FTAB_ENTRY_SIZE
        tag_bytes, load_address, region_size, _ = struct.unpack_from(
            "<4sIII", blob, base
        )
        regions.append(
            {
                "index": index,
                "tag": tag_bytes.decode("ascii", "replace"),
                "load_address": load_address,
                "region_size": region_size,
            }
        )
    return regions


def parse(path: pathlib.Path) -> dict:
    """Decode the FTAB directory into a manifest dict."""
    blob = path.read_bytes()
    if len(blob) < FTAB_HEADER_SIZE:
        raise FtabError(f"{path} is too small to hold an FTAB header")

    magic = blob[FTAB_MAGIC_OFFSET : FTAB_MAGIC_OFFSET + 4]
    if magic != FTAB_MAGIC:
        raise FtabError(
            f"{path}: expected {FTAB_MAGIC!r} at 0x{FTAB_MAGIC_OFFSET:02x}, "
            f"found {magic!r}"
        )

    owner = blob[FTAB_OWNER_OFFSET : FTAB_OWNER_OFFSET + 4].decode(
        "ascii", "replace"
    )
    (count,) = struct.unpack_from("<I", blob, FTAB_COUNT_OFFSET)
    directory_end = FTAB_HEADER_SIZE + count * FTAB_ENTRY_SIZE
    if directory_end > len(blob):
        raise FtabError(
            f"{path}: directory of {count} entries runs past end of file"
        )

    entries = []
    for index in range(count):
        base = FTAB_HEADER_SIZE + index * FTAB_ENTRY_SIZE
        tag_bytes, offset, size, pad = struct.unpack_from("<4sIII", blob, base)
        tag = tag_bytes.decode("ascii", "replace")
        if offset + size > len(blob):
            raise FtabError(
                f"{path}: entry {index} ({tag}) at 0x{offset:x}+0x{size:x} "
                "runs past end of file"
            )
        payload = blob[offset : offset + size]
        entries.append(
            {
                "index": index,
                "tag": tag,
                "offset": offset,
                "size": size,
                "reserved": pad,
                "sha256": hashlib.sha256(payload).hexdigest(),
                "note": describe_tag(tag),
            }
        )

    # The invariant that makes the header size self-checking: payload data
    # begins immediately after the directory.
    if entries:
        first = min(entry["offset"] for entry in entries)
        if first != directory_end:
            raise FtabError(
                f"{path}: first payload at 0x{first:x}, expected the directory "
                f"to end at 0x{directory_end:x}"
            )

    by_tag = {entry["tag"]: entry for entry in entries}

    # `bver` is a plain ASCII banner.  Lifting it into the manifest makes the
    # firmware build identifiable without redistributing any firmware bytes.
    banner = None
    if "bver" in by_tag:
        raw = blob[by_tag["bver"]["offset"] : ][: by_tag["bver"]["size"]]
        banner = raw.split(b"\x00", 1)[0].decode("ascii", "replace").strip()

    # `2ftb` is a nested FTAB whose entries are not payload slices of this file
    # -- their offsets and sizes are chip-side load addresses and region sizes.
    # It is the firmware load map, so it is decoded but never hashed as data.
    load_map = None
    if "2ftb" in by_tag:
        load_map = parse_load_map(blob, by_tag["2ftb"]["offset"])

    digest = sha256_file(path)
    return {
        "schema_version": MANIFEST_SCHEMA_VERSION,
        "build_banner": banner,
        "load_map": load_map,
        "target": TARGET,
        "compatible": COMPATIBLE,
        "chipset": CHIPSET,
        "firmware_variant": FIRMWARE_VARIANT,
        "pci": PCI,
        "container": {
            "source_member": IPSW_MEMBER,
            "bytes": len(blob),
            "sha256": digest,
            "owner_tag": owner,
            "entry_count": count,
            "directory_end": directory_end,
            "matches_pinned_payload": digest == PINNED_FTAB_SHA256,
            "pinned_payload_sha256": PINNED_FTAB_SHA256,
            "pinned_payload_source": PINNED_FTAB_SOURCE,
        },
        "entries": entries,
    }


def print_table(manifest: dict) -> None:
    container = manifest["container"]
    print(f"FTAB {container['source_member']}")
    print(f"  bytes        {container['bytes']} ({container['bytes'] / 1e6:.1f} MB)")
    print(f"  sha256       {container['sha256']}")
    print(f"  owner tag    {container['owner_tag']!r}")
    print(f"  entries      {container['entry_count']}")
    if container["matches_pinned_payload"]:
        matches = "yes"
    else:
        matches = "NO -- layout notes were verified against a different build"
    print(f"  pinned match {matches}")
    if manifest.get("build_banner"):
        print(f"  build        {manifest['build_banner']}")
    print()
    print(f"{'#':>3}  {'tag':<6} {'offset':>10} {'size':>10}  note")
    print(f"{'-' * 3}  {'-' * 6} {'-' * 10} {'-' * 10}  {'-' * 52}")
    for entry in manifest["entries"]:
        print(
            f"{entry['index']:>3}  {entry['tag']:<6} "
            f"0x{entry['offset']:08x} 0x{entry['size']:08x}  {entry['note']}"
        )
    unknown = [e["tag"] for e in manifest["entries"] if e["note"].startswith("UNKNOWN")]
    if unknown:
        print()
        print(f"{len(unknown)} tag(s) not yet correlated: {' '.join(sorted(set(unknown)))}")

    load_map = manifest.get("load_map")
    if load_map:
        print()
        print(f"chip-side load map (nested 2ftb, {len(load_map)} regions) -- "
              "addresses are Centauri-side, not file offsets")
        print(f"{'#':>3}  {'tag':<6} {'load addr':>12} {'region size':>12}")
        print(f"{'-' * 3}  {'-' * 6} {'-' * 12} {'-' * 12}")
        for region in load_map:
            print(
                f"{region['index']:>3}  {region['tag']:<6} "
                f"0x{region['load_address']:010x} 0x{region['region_size']:010x}"
            )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    p_extract = sub.add_parser("extract", help="pull ftab.bin out of the IPSW")
    p_extract.add_argument("--ipsw", type=pathlib.Path, required=True)
    p_extract.add_argument("--out-dir", type=pathlib.Path, required=True)

    p_parse = sub.add_parser("parse", help="decode an already-extracted ftab.bin")
    p_parse.add_argument("--ftab", type=pathlib.Path, required=True)
    p_parse.add_argument("--manifest", type=pathlib.Path)

    p_manifest = sub.add_parser("manifest", help="extract then parse")
    p_manifest.add_argument("--ipsw", type=pathlib.Path, required=True)
    p_manifest.add_argument("--out-dir", type=pathlib.Path, required=True)
    p_manifest.add_argument("--manifest", type=pathlib.Path)

    args = parser.parse_args(argv)

    try:
        if args.command == "extract":
            path = extract(args.ipsw, args.out_dir)
            print(f"{path}  {sha256_file(path)}")
            return 0

        if args.command == "parse":
            ftab = args.ftab
        else:
            ftab = extract(args.ipsw, args.out_dir)

        manifest = parse(ftab)
        print_table(manifest)
        if args.manifest:
            args.manifest.parent.mkdir(parents=True, exist_ok=True)
            args.manifest.write_text(json.dumps(manifest, indent=2) + "\n")
            print()
            print(f"manifest written to {args.manifest}")
        return 0
    except FtabError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
