#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Generate and Authenticode-sign driver catalogs, all of them in one VM boot.

MakeCat only runs on Windows, so a throwaway WinPE VM hashes each staged
package and the host signs the result with the WDK OEM test key. That part is
unavoidable. Booting a VM per driver was not: this attaches every requested
stage as its own removable disk, boots once, and signs everything that comes
back. Fourteen boots of up to 240 s each become one.

    tools/catalog.py --all
    tools/catalog.py apple-serial apple-nvme-internal
    tools/catalog.py --all --plan          # print the plan, boot nothing

Drivers are entries in tools/catalog/drivers.json. Adding one is a table entry,
not a copy of this file; it used to be a copy of this file, a copy of the guest
.cmd and a copy of the winpeshl.ini, which is how one operation came to occupy
43 files.

Environment:
    AURORA_ASAHI_WORKSPACE   toolchain workspace (required)
    QEMU, UEFI_CODE, WINDOWS_SETUP_TREE, WDK_ROOT, OSSLSIGNCODE   overrides
    QEMU_CATALOG_LOCK        host lock, shared with other QEMU users
"""

from __future__ import annotations

import argparse
import json
import os  # noqa: F401  (used by BUILD, below)
import plistlib
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
# Stage images are build output, not source. AURORA_BUILD_ROOT lets CI and a
# second checkout point at the tree that actually has them.
BUILD = Path(os.environ.get("AURORA_BUILD_ROOT", REPO))
TABLE = REPO / "tools" / "catalog" / "drivers.json"
GUEST_CMD = REPO / "integration" / "winpe" / "catalog-startnet.cmd"
GUEST_SHELL = REPO / "integration" / "winpe" / "catalog-winpeshl.ini"
STAGE_TAG = "NTASI-CATALOG-STAGE.TAG"

# QEMU tops out well before this, but each extra stage disk is another package
# for MakeCat to hash inside the same boot.
PER_DRIVER_TIMEOUT_FLOOR = 240


class Failure(SystemExit):
    def __init__(self, message: str):
        super().__init__(f"catalog: {message}")


def need(path: Path, what: str) -> Path:
    if not path.exists():
        raise Failure(f"missing {what}: {path}")
    return path


def tool(name: str) -> str:
    found = shutil.which(name)
    if not found:
        raise Failure(f"missing command: {name}")
    return found


def load_table() -> dict:
    return json.loads(TABLE.read_text(encoding="utf-8"))


class Workspace:
    """Where the Windows toolchain lives. Nothing here is machine-specific."""

    def __init__(self):
        root = os.environ.get("AURORA_ASAHI_WORKSPACE")
        if not root:
            raise Failure("set AURORA_ASAHI_WORKSPACE to the toolchain workspace")
        self.root = Path(root)
        self.qemu = Path(os.environ.get("QEMU", self.root / "build/qemu-aic2/qemu-system-aarch64"))
        self.firmware = Path(os.environ.get(
            "UEFI_CODE", self.root / "build/vm/hvf-native-gic-smoke/firmware/edk2-aarch64-code.fd"))
        self.setup_tree = Path(os.environ.get(
            "WINDOWS_SETUP_TREE", self.root / "build/vm/hvf-aic3-driver/iso-tree"))
        self.wdk = Path(os.environ.get("WDK_ROOT", self.root / "build/deps/wdk-arm64-26100.6584/package/c"))
        self.signer = os.environ.get("OSSLSIGNCODE") or tool("osslsigncode")
        self.lock = os.environ.get("QEMU_CATALOG_LOCK", "/tmp/ntasi-qemu-catalog.lock")

    def check(self):
        need(self.qemu, "qemu binary")
        need(self.firmware, "UEFI firmware")
        need(self.setup_tree / "sources/boot.wim", "WinPE boot.wim")
        need(self.setup_tree / "efi/microsoft/boot/efisys_noprompt.bin", "El Torito image")
        need(self.wdk / "tools/certificates/OEM_Test_Cert_2017.pfx", "OEM test key")
        need(self.wdk / "tools/certificates/OEM_Intermediate_Cert_2017.cer", "OEM intermediate")


def build_iso(ws: Workspace, work: Path) -> Path:
    """One WinPE ISO for the whole batch, carrying the generic guest script."""
    setup = work / "setup"
    subprocess.run(["cp", "-cR", str(ws.setup_tree), str(setup)], check=True)
    subprocess.run(["chmod", "-R", "u+w", str(setup)], check=True)
    (setup / "sources/install.wim").unlink(missing_ok=True)
    script = "\n".join([
        rf"add '{GUEST_CMD}' '\Windows\System32\ntasi-catalog.cmd'",
        rf"add '{GUEST_SHELL}' '\Windows\System32\winpeshl.ini'",
        "",
    ])
    subprocess.run([tool("wimlib-imagex"), "update", str(setup / "sources/boot.wim"), "2", "--check"],
                   input=script, text=True, check=True, stdout=subprocess.DEVNULL)
    iso = work / "catalog-winpe.iso"
    subprocess.run([
        tool("xorriso"), "-as", "mkisofs", "-iso-level", "3", "-full-iso9660-filenames",
        "-J", "-joliet-long", "-R", "-volid", "NTASI_CATALOG", "-eltorito-alt-boot",
        "-e", "efi/microsoft/boot/efisys_noprompt.bin", "-no-emul-boot",
        "-o", str(iso), str(setup),
    ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return iso


def run_vm(ws: Workspace, iso: Path, stages: list[Path], timeout: int, log: Path):
    args = [
        tool("lockf"), ws.lock, str(ws.qemu),
        "-machine", "virt,gic-version=3,its=off", "-accel", "hvf", "-cpu", "host",
        "-smp", "4", "-m", "4G", "-bios", str(ws.firmware),
        "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
        "-drive", f"if=none,id=setup,format=raw,file={iso},readonly=on",
        "-device", "usb-storage,drive=setup,removable=on,bootindex=1",
    ]
    for index, image in enumerate(stages):
        args += [
            "-drive", f"if=none,id=stage{index},format=raw,file={image.resolve()},cache=unsafe",
            "-device", f"usb-storage,drive=stage{index},removable=on",
        ]
    args += ["-nic", "none", "-serial", f"file:{log}", "-display", "none", "-no-reboot"]

    proc = subprocess.Popen(args)
    deadline = time.monotonic() + timeout
    while proc.poll() is None:
        if time.monotonic() >= deadline:
            proc.terminate()
            proc.wait(timeout=30)
            raise Failure(f"catalog VM timed out after {timeout}s; serial log: {log}")
        time.sleep(2)
    if proc.returncode:
        raise Failure(f"catalog VM exited {proc.returncode}; serial log: {log}")


def attach(image: Path) -> tuple[str, Path]:
    out = subprocess.run([tool("hdiutil"), "attach", "-nobrowse", "-plist", str(image)],
                         check=True, capture_output=True).stdout
    entities = plistlib.loads(out).get("system-entities", [])
    mounts = [e for e in entities if e.get("mount-point")]
    if len(mounts) != 1:
        raise Failure(f"{image} did not mount exactly once")
    return mounts[0]["dev-entry"], Path(mounts[0]["mount-point"])


def detach(device: str):
    subprocess.run([tool("hdiutil"), "detach", device], check=False,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def sign_and_seal(ws: Workspace, name: str, spec: dict, work: Path) -> list[str]:
    image = BUILD / spec["stage_image"]
    stage = BUILD / spec["stage"]
    device, mount = attach(image)
    try:
        result = (mount / "results/catalog-winpe.result").read_text(errors="ignore").strip()
        if result != "0":
            log = mount / "results/make-catalog.log"
            tail = log.read_text(errors="ignore")[-4000:] if log.is_file() else "(no log)"
            raise Failure(f"{name}: guest MakeCat returned {result or 'nothing'}\n{tail}")
        signed = []
        for catalog in spec["catalogs"]:
            produced = mount / "package" / catalog
            if not produced.is_file():
                raise Failure(f"{name}: guest did not create {catalog}")
            out = work / f"{name}-{catalog}"
            subprocess.run([
                ws.signer, "sign",
                "-pkcs12", str(ws.wdk / "tools/certificates/OEM_Test_Cert_2017.pfx"), "-pass", "",
                "-ac", str(ws.wdk / "tools/certificates/OEM_Intermediate_Cert_2017.cer"),
                "-h", "sha256", "-n", spec["sign_names"][catalog],
                "-in", str(produced), "-out", str(out),
            ], check=True, stdout=subprocess.DEVNULL)
            shutil.move(out, produced)
            shutil.copyfile(produced, stage / "package" / catalog)
            signed.append(catalog)
        sums = subprocess.run(
            "find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | xargs -0 shasum -a 256",
            shell=True, cwd=stage, check=True, capture_output=True, text=True).stdout
        (stage / "SHA256SUMS.txt").write_text(sums)
        (mount / "SHA256SUMS.txt").write_text(sums)
        subprocess.run(["sync"], check=False)
        return signed
    finally:
        detach(device)


def main() -> int:
    table = load_table()
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("drivers", nargs="*", help=f"one or more of: {', '.join(sorted(table))}")
    parser.add_argument("--all", action="store_true", help="every driver in the table")
    parser.add_argument("--plan", action="store_true", help="print the plan and boot nothing")
    parser.add_argument("--verify", action="store_true", help="run each package's verifier afterwards")
    args = parser.parse_args()

    names = sorted(table) if args.all else args.drivers
    if not names:
        parser.error("name at least one driver, or pass --all")
    unknown = [n for n in names if n not in table]
    if unknown:
        raise Failure(f"unknown driver(s): {', '.join(unknown)}")

    stages = []
    for name in names:
        image = BUILD / table[name]["stage_image"]
        need(image, f"{name} stage image")
        stages.append(image)
    timeout = max(PER_DRIVER_TIMEOUT_FLOOR,
                  max(table[n]["timeout_seconds"] for n in names) + 60 * (len(names) - 1))

    if args.plan:
        print(f"one boot, {len(names)} stage disks, {timeout}s budget")
        for name in names:
            spec = table[name]
            print(f"  {name:26} {spec['stage_image']:44} {', '.join(spec['catalogs'])}")
        return 0

    ws = Workspace()
    ws.check()
    for name in names:
        stage_dir = BUILD / table[name]["stage"]
        need(stage_dir / "package", f"{name} staged package")
        # The guest finds a disk by this tag, so every stage carries the same one.
        (Path(stage_dir) / STAGE_TAG).write_text(name + "\n")

    with tempfile.TemporaryDirectory(prefix="ntasi-catalog.") as tmp:
        work = Path(tmp)
        iso = build_iso(ws, work)
        log = work / "serial.log"
        print(f"booting one catalog VM for {len(names)} driver(s), {timeout}s budget")
        try:
            run_vm(ws, iso, stages, timeout, log)
        except Failure:
            shutil.copyfile(log, BUILD / "build" / "catalog-last-serial.log")
            raise
        for name in names:
            signed = sign_and_seal(ws, name, table[name], work)
            print(f"  {name}: signed {', '.join(signed)}")

    if args.verify:
        for name in names:
            verifier = table[name].get("verify")
            if not verifier:
                print(f"  {name}: no verifier in the table", file=sys.stderr)
                continue
            subprocess.run(["sh", str(REPO / verifier), str(BUILD / table[name]["stage"])], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
