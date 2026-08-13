#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode Apple's own ACIPC interface description for the Centauri radio.

The J813 (M5 Air) wireless part -- ADT name `centauri`, silicon part `t2026` --
speaks a transport Apple calls `acipc` (Apple Converged IPC).  macOS ships a
machine-readable description of that transport, per PCIe function, as plain
plists inside the DriverKit AirshipDK framework:

    /System/DriverKit/System/Library/PrivateFrameworks/AirshipDK.framework/
        t2026-CentauriControl.plist
        t2026-CentauriAlpha.plist            (Wi-Fi)
        t2026-CentauriBeta.plist             (Bluetooth)
        t2026-CentauriAlpha_AlphaPrimeFPGA.plist   (pre-silicon bring-up)
        t2026-CentauriBeta_BetaPrimeFPGA.plist     (pre-silicon bring-up)

Each gives the BAR-relative register offsets, the doorbell layout and mode, the
exec-stage enumeration, and every transfer ring with its id, size, footer size
and doorbell selector.  That is the whole transport contract, so the transport
layer of a Windows driver needs transcription and verification rather than
reverse engineering.

This tool reads those plists and emits either a human-readable report, a JSON
table, or a candidate C header.  Deriving the tables from the artifact -- rather
than hand-copying them into a document -- means they can be regenerated when
macOS updates, and any change shows up as a diff.

The FPGA variants describe pre-silicon bring-up boards.  They are decoded when
asked for, but `--variant ship` (the default) selects the shipping-silicon
plists, which are the authoritative ones for J813.

Nothing here reads or redistributes firmware.  These plists are interface
description, not code.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import plistlib
import sys


AIRSHIP_DIR = pathlib.Path(
    "/System/DriverKit/System/Library/PrivateFrameworks/AirshipDK.framework"
)
CHIPSET = "t2026"

# function name -> (ship plist stem, FPGA plist stem or None)
FUNCTIONS = {
    "control": (f"{CHIPSET}-CentauriControl", None),
    "alpha": (f"{CHIPSET}-CentauriAlpha", f"{CHIPSET}-CentauriAlpha_AlphaPrimeFPGA"),
    "beta": (f"{CHIPSET}-CentauriBeta", f"{CHIPSET}-CentauriBeta_BetaPrimeFPGA"),
}

# What each function is, from the J813 ADT and the dext IOPCIMatch values.
FUNCTION_ROLE = {
    "control": "PCIe fn0 -- management, coex, system events  (106b:1900, 106b:1901)",
    "alpha": "PCIe fn1 -- Wi-Fi                              (106b:1902)",
    "beta": "PCIe fn2 -- Bluetooth                           (106b:1903, 106b:1181)",
}

# The register names ACIPC defines, in the order a driver touches them during
# bring-up.  Ordering is editorial; the offsets are Apple's.
REGISTER_ORDER = [
    "ipc_status",
    "context_info_address_lo",
    "context_info_address_hi",
    "window_base_lo",
    "window_base_hi",
    "window_size",
    "sleep_control",
    "ipc_control",
]


class DecodeError(RuntimeError):
    """A plist was missing or did not have the shape this decoder expects."""


def load_plist(path: pathlib.Path) -> dict:
    if not path.is_file():
        raise DecodeError(
            f"{path} not found -- this decoder needs a macOS host that ships "
            "AirshipDK (the Centauri DriverKit support framework)"
        )
    with path.open("rb") as handle:
        return plistlib.load(handle)


def reg(entry: object) -> dict | None:
    """Normalise a {bank, offset[, width]} register reference."""
    if not isinstance(entry, dict) or "offset" not in entry:
        return None
    return {
        "bank": entry.get("bank", 0),
        "offset": entry["offset"],
        "width": entry.get("width", 4),
    }


def decode_function(name: str, path: pathlib.Path) -> dict:
    plist = load_plist(path)

    stages = {}
    for stage_name, stage in (plist.get("main_ipc_stages") or {}).items():
        registers = {}
        for reg_name, ref in (stage.get("registers") or {}).items():
            normalised = reg(ref)
            if normalised:
                registers[reg_name] = normalised
        stages[stage_name] = {
            "version": stage.get("version"),
            "tr_index_count": stage.get("tr_index_count"),
            "cr_index_count": stage.get("cr_index_count"),
            "ipc_running_timeout": stage.get("ipc_running_timeout"),
            "scratch_size": stage.get("scratch_size"),
            "mtr": stage.get("mtr"),
            "mcr": stage.get("mcr"),
            "registers": registers,
        }

    doorbells = {}
    for db_name, db in (plist.get("doorbells") or {}).items():
        doorbells[db_name] = {
            "register": reg(db.get("register")),
            "mode": db.get("mode"),
            "vector": db.get("vector"),
            "value": db.get("value"),
            "count": (db.get("multi") or {}).get("count"),
            "ipc_stage": db.get("ipc_stage"),
            "resource": db.get("resource"),
            "min_interval_usec": db.get("min_interval_usec"),
        }

    rings = []
    for ring_name, ring in (plist.get("transfer_rings") or {}).items():
        rings.append(
            {
                "name": ring_name,
                "id": ring.get("id"),
                "resource": ring.get("resource"),
                "ring_size": ring.get("ring_size"),
                "doorbell": (ring.get("doorbell") or {}).get("name"),
                "doorbell_selector": (ring.get("doorbell") or {}).get("selector"),
                "index_array_vector": ring.get("index_array_vector"),
                "transfer_footer_size": ring.get("transfer_footer_size"),
                "completion_footer_size": ring.get("completion_footer_size"),
                "in_place": ring.get("in_place"),
                "exec_stage": ring.get("exec_stage"),
            }
        )
    rings.sort(key=lambda item: (item["id"] is None, item["id"]))

    exec_stages = {
        stage_name: stage.get("value")
        for stage_name, stage in (plist.get("exec_stages") or {}).items()
    }

    return {
        "function": name,
        "role": FUNCTION_ROLE.get(name, ""),
        "source": str(path),
        "protocol": plist.get("protocol"),
        "chipset": plist.get("chipset"),
        "device_info": plist.get("device_info"),
        "interrupts": plist.get("interrupts"),
        "exec_stages": dict(sorted(exec_stages.items(), key=lambda kv: kv[1] or 0)),
        "main_ipc_stages": stages,
        "doorbells": doorbells,
        "memory_regions": plist.get("memory_regions"),
        "resources": sorted((plist.get("resources") or {}).keys()),
        "transfer_rings": rings,
        "limits": plist.get("limits"),
        "driver_ioservice_params": plist.get("driver_ioservice_params"),
    }


def decode_all(directory: pathlib.Path, variant: str) -> dict:
    functions = {}
    for name, (ship_stem, fpga_stem) in FUNCTIONS.items():
        stem = ship_stem
        if variant == "fpga":
            if fpga_stem is None:
                continue
            stem = fpga_stem
        functions[name] = decode_function(name, directory / f"{stem}.plist")
    return {"chipset": CHIPSET, "variant": variant, "functions": functions}


def report(decoded: dict) -> None:
    print(f"Centauri ACIPC interface -- chipset {decoded['chipset']}, "
          f"variant '{decoded['variant']}'")
    for name, fn in decoded["functions"].items():
        print()
        print("=" * 78)
        print(f"{name}  --  {fn['role']}")
        print(f"  source   {fn['source']}")
        print(f"  protocol {fn['protocol']}")

        stages = fn["exec_stages"]
        print(f"  exec stages: " + ", ".join(f"{k}={v}" for k, v in stages.items()))

        info = fn.get("device_info") or {}
        stage_reg = reg(info.get("exec_stage"))
        if stage_reg:
            print(f"  exec_stage register: bank {stage_reg['bank']} "
                  f"offset 0x{stage_reg['offset']:04x} "
                  f"(interrupt '{info.get('exec_stage_interrupt')}')")

        for stage_name, stage in fn["main_ipc_stages"].items():
            version = stage["version"]
            pretty = f"0x{version:x}" if isinstance(version, int) else version
            print()
            print(f"  IPC stage '{stage_name}'  version {pretty}  "
                  f"tr_index_count={stage['tr_index_count']} "
                  f"cr_index_count={stage['cr_index_count']}")
            print(f"    {'register':<26} {'bank':>4} {'offset':>8} {'width':>6}")
            print(f"    {'-' * 26} {'-' * 4} {'-' * 8} {'-' * 6}")
            registers = stage["registers"]
            ordered = [n for n in REGISTER_ORDER if n in registers]
            ordered += [n for n in sorted(registers) if n not in REGISTER_ORDER]
            for reg_name in ordered:
                item = registers[reg_name]
                print(f"    {reg_name:<26} {item['bank']:>4} "
                      f"0x{item['offset']:06x} {item['width']:>6}")

        print()
        print(f"  {'doorbell':<18} {'bank':>4} {'offset':>8} {'mode':<17} "
              f"{'vec':>4} {'count':>6}")
        print(f"  {'-' * 18} {'-' * 4} {'-' * 8} {'-' * 17} {'-' * 4} {'-' * 6}")
        for db_name, db in fn["doorbells"].items():
            item = db["register"] or {"bank": 0, "offset": 0}
            count = db["count"] if db["count"] is not None else ""
            print(f"  {db_name:<18} {item['bank']:>4} 0x{item['offset']:06x} "
                  f"{str(db['mode']):<17} {str(db['vector']):>4} {str(count):>6}")

        rings = fn["transfer_rings"]
        print()
        print(f"  transfer rings ({len(rings)}):")
        print(f"    {'id':>3} {'name':<14} {'resource':<13} {'size':>6} "
              f"{'doorbell':<16} {'sel':>4} {'tfoot':>6} {'cfoot':>6}")
        print(f"    {'-' * 3} {'-' * 14} {'-' * 13} {'-' * 6} "
              f"{'-' * 16} {'-' * 4} {'-' * 6} {'-' * 6}")
        for ring in rings:
            sel = ring["doorbell_selector"]
            print(
                f"    {str(ring['id']):>3} {ring['name']:<14} "
                f"{str(ring['resource']):<13} {str(ring['ring_size']):>6} "
                f"{str(ring['doorbell']):<16} {str(sel) if sel is not None else '':>4} "
                f"{str(ring['transfer_footer_size'] or ''):>6} "
                f"{str(ring['completion_footer_size'] or ''):>6}"
            )


def c_identifier(text: str) -> str:
    return "".join(ch if ch.isalnum() else "_" for ch in text).upper()


def emit_header(decoded: dict) -> str:
    lines = [
        "/* SPDX-License-Identifier: MIT */",
        "/*",
        " * Centauri (Apple t2026) ACIPC transport constants.",
        " *",
        " * GENERATED by tools/decode-centauri-acipc-plist.py from Apple's own",
        " * interface description in AirshipDK.framework.  Do not hand-edit --",
        " * regenerate instead, so a macOS change shows up as a diff.",
        " *",
        f" * chipset {decoded['chipset']}, variant '{decoded['variant']}'",
        " */",
        "",
        "#ifndef NTASI_CENTAURI_ACIPC_H",
        "#define NTASI_CENTAURI_ACIPC_H",
        "",
        "#include <stdint.h>",
        "",
    ]
    for name, fn in decoded["functions"].items():
        prefix = f"NTASI_CENTAURI_{c_identifier(name)}"
        lines.append(f"/* {name}: {fn['role']} */")
        for stage_name, stage in fn["main_ipc_stages"].items():
            stage_prefix = f"{prefix}_{c_identifier(stage_name)}"
            version = stage["version"]
            if isinstance(version, int):
                lines.append(f"#define {stage_prefix}_IPC_VERSION 0x{version:04x}u")
            for reg_name in REGISTER_ORDER:
                item = stage["registers"].get(reg_name)
                if item:
                    lines.append(
                        f"#define {stage_prefix}_{c_identifier(reg_name)} "
                        f"0x{item['offset']:04x}u"
                    )
            if stage["tr_index_count"] is not None:
                lines.append(
                    f"#define {stage_prefix}_TR_INDEX_COUNT "
                    f"{stage['tr_index_count']}u"
                )
            if stage["cr_index_count"] is not None:
                lines.append(
                    f"#define {stage_prefix}_CR_INDEX_COUNT "
                    f"{stage['cr_index_count']}u"
                )
        for db_name, db in fn["doorbells"].items():
            item = db["register"]
            if not item:
                continue
            db_prefix = f"{prefix}_DB_{c_identifier(db_name)}"
            lines.append(f"#define {db_prefix} 0x{item['offset']:04x}u")
            if db["count"] is not None:
                lines.append(f"#define {db_prefix}_COUNT {db['count']}u")
        for stage_name, value in fn["exec_stages"].items():
            lines.append(
                f"#define {prefix}_EXEC_STAGE_{c_identifier(stage_name)} {value}u"
            )
        for ring in fn["transfer_rings"]:
            if ring["id"] is None:
                continue
            lines.append(
                f"#define {prefix}_RING_{c_identifier(ring['name'])} {ring['id']}u"
            )
        lines.append("")
    lines.append("#endif /* NTASI_CENTAURI_ACIPC_H */")
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument(
        "--airship-dir", type=pathlib.Path, default=AIRSHIP_DIR,
        help="directory holding the t2026-Centauri*.plist files",
    )
    parser.add_argument(
        "--variant", choices=("ship", "fpga"), default="ship",
        help="'ship' = shipping silicon (authoritative for J813); "
             "'fpga' = pre-silicon bring-up boards",
    )
    parser.add_argument(
        "--format", choices=("report", "json", "header"), default="report",
    )
    parser.add_argument("--out", type=pathlib.Path)
    args = parser.parse_args(argv)

    try:
        decoded = decode_all(args.airship_dir, args.variant)
    except DecodeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    if args.format == "json":
        text = json.dumps(decoded, indent=2) + "\n"
    elif args.format == "header":
        text = emit_header(decoded)
    else:
        text = None

    if text is None:
        report(decoded)
    elif args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text)
        print(f"written to {args.out}")
    else:
        print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
