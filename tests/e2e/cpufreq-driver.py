#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile and replay the real KMDF driver's lifecycle with traced OS/MMIO services."""
import argparse
import hashlib
import json
import pathlib
import re
import struct
import shutil
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[2]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    fixture = ROOT / "tests/e2e/cpufreq-wdf/j813-resource-map.json"
    capture = json.loads(fixture.read_text())
    raw = bytes.fromhex(capture["cm_resource_list_hex"])
    if len(raw) != capture["length"] or hashlib.sha256(raw).hexdigest() != capture["sha256"]:
        raise SystemExit("captured resource bytes do not match their evidence hash")
    captured_binary = out / "captured-cm-resource-list.bin"
    captured_binary.write_bytes(raw)
    level_fixture = ROOT / "tests/e2e/cpufreq-wdf/j813-cpu-levels.json"
    levels = json.loads(level_fixture.read_text())
    level_source = level_fixture.parent / levels["source_file"]
    if digest(level_source) != levels["source_sha256"]:
        raise SystemExit("public bounded DTS does not match pinned source hash")
    tables = []
    for cluster, label in levels["clusters"].items():
        table = re.search(r"\b" + re.escape(label) + r":\s*opp-table-\d+\s*\{(.*?)\n\t\};",
                          level_source.read_text(), re.S)
        if not table:
            raise SystemExit("missing qualified OPP table: " + cluster)
        pairs = [(int(hz) // 1000, int(level)) for hz, level in re.findall(
            r"opp-hz\s*=\s*/bits/\s*64\s*<(\d+)>;\s*opp-level\s*=\s*<(\d+)>;", table[1])]
        if len(pairs) != levels["counts"][len(tables)] or any(
                level != i + 1 for i, (_, level) in enumerate(pairs)):
            raise SystemExit("unexpected bounded public ladder")
        tables.append(pairs)
    ladder_binary = out / "qualified-levels.bin"
    ladder_binary.write_bytes(b"".join(struct.pack("<I", len(table)) + b"".join(
        struct.pack("<II", level, khz) for khz, level in table) for table in tables))
    madt_fixture = ROOT / "tests/e2e/cpufreq-wdf/j813-madt.json"
    madt = json.loads(madt_fixture.read_text())
    madt_raw = bytes.fromhex(madt["madt_hex"])
    if len(madt_raw) != madt["length"] or hashlib.sha256(madt_raw).hexdigest() != madt["sha256"]:
        raise SystemExit("captured MADT does not match its evidence hash")
    madt_binary = out / "captured-madt.bin"
    madt_binary.write_bytes(madt_raw)
    compiler = shutil.which("clang")
    if not compiler:
        raise SystemExit("clang is required")
    sources = [ROOT / "tests/e2e/cpufreq-driver-host.c",
               ROOT / "drivers/AppleCpuFreq/AppleCpuFreqCore.c"]
    inputs = sources + [fixture, madt_fixture, level_fixture, level_source, ROOT / "tools/cpufreq-control.c", pathlib.Path(__file__).resolve()] + list((ROOT / "tests/e2e/cpufreq-wdf").glob("*.h")) + [
        ROOT / "drivers/AppleCpuFreq" / name for name in
        ("AppleCpuFreq.c", "AppleCpuFreq.h", "AppleCpuFreqCore.h", "AppleCpuFreqIoctl.h")]
    command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unknown-pragmas",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
               "-I", str(ROOT / "tests/e2e/cpufreq-wdf"), *map(str, sources),
               "-o", str(out / "replay")]
    receipt = {"schema": 1, "command": command, "scope": "production KMDF lifecycle; simulated OS/MMIO",
               "hardware_qualified": False, "captured_resource_sha256": capture["sha256"], "public_opp_source_sha256": levels["source_sha256"], "input_sha256": {str(p.relative_to(ROOT)): digest(p) for p in inputs}}
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
        (out / "compile.log").write_text(result.stdout + result.stderr)
        receipt["compile_returncode"] = result.returncode
        if result.returncode == 0:
            result = subprocess.run([str(out / "replay"), str(captured_binary), str(ladder_binary), str(madt_binary)], capture_output=True, text=True, timeout=15)
            (out / "trace.jsonl").write_text(result.stdout)
            (out / "stderr.log").write_text(result.stderr)
            receipt["run_returncode"] = result.returncode
            events = []
            malformed = []
            for line_no, line in enumerate(result.stdout.splitlines(), 1):
                try:
                    events.append(json.loads(line))
                except json.JSONDecodeError:
                    malformed.append(line_no)
            receipt["malformed_lines"] = malformed
            receipt["passed_scenarios"] = [e["case"] for e in events if e.get("event") == "pass"]
            receipt["mmio_write_count"] = sum(e.get("event") == "write64" for e in events)
            receipt["complete"] = bool(events and not malformed and
                                       events[-1].get("result") == "pass" and result.returncode == 0)
    except subprocess.TimeoutExpired as exc:
        receipt["timeout_seconds"] = exc.timeout
        (out / "timeout-stdout.bin").write_bytes(exc.stdout or b"")
        (out / "timeout-stderr.bin").write_bytes(exc.stderr or b"")
    except OSError as exc:
        receipt["error"] = str(exc)
    receipt["artifact_sha256"] = {p.name: digest(p) for p in out.iterdir() if p.is_file()}
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps({"complete": receipt.get("complete", False), "scenarios": len(receipt.get("passed_scenarios", [])),
                      "receipt": str(out / "receipt.json")}))
    return 0 if receipt.get("complete") else 1


if __name__ == "__main__":
    raise SystemExit(main())
