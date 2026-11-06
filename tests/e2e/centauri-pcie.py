#!/usr/bin/env python3
"""Retain an offline PCIe reset/drain E2E binary, source snapshot and traces."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
REPO = Path(__file__).resolve().parents[2]
CASES = ("success", "identity", "cap-loop", "gpio", "phy", "link", "io", "no-flr", "pending",
         "bar-high-mask", "window-readback", "msi-readback", "bar-readback")
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    out = parser.parse_args().out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    files = ("drivers/AppleCentauriCommon/CentauriPcieCore.c", "drivers/AppleCentauriCommon/CentauriPcieCore.h",
             "tests/e2e/centauri-pcie.c", "tests/e2e/centauri-pcie.py")
    source = out / "source"
    for name in files:
        target = source / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / name, target)
    binary = out / "pcie-e2e"
    command = [os.environ.get("CC", "clang"), "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
               "-fsanitize=address,undefined", "-g", "-I" + str(source / "drivers/AppleCentauriCommon"),
               str(source / files[0]), str(source / files[2]), "-o", str(binary)]
    process = subprocess.run(command, capture_output=True, text=True)
    (out / "compile.log").write_text(json.dumps(command) + "\n" + process.stdout + process.stderr)
    process.check_returncode()
    results = []
    for case in CASES:
        process = subprocess.run([str(binary), case], capture_output=True, text=True)
        trace = out / (case + ".jsonl")
        trace.write_text(process.stdout)
        (out / (case + ".stderr")).write_text(process.stderr)
        process.check_returncode()
        if process.stderr:
            raise RuntimeError(process.stderr)
        result = json.loads(process.stdout.splitlines()[-1])
        if result.get("result") != "passed" or result.get("case") != case:
            raise RuntimeError("invalid result for " + case)
        result["trace_sha256"] = sha(trace)
        results.append(result)
    report = {"result": "passed", "hardware_accessed": False, "hardware_qualified": False,
              "scope": "PCIe reset/drain engine with endpoint/link model; WDF not executed",
              "source": str(source), "sources": {name: sha(source / name) for name in files},
              "binary_sha256": sha(binary), "cases": results}
    (out / "pcie-result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: {len(results)} PCIe scenarios; {out / 'pcie-result.json'}")
if __name__ == "__main__":
    main()
