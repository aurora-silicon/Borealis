#!/usr/bin/env python3
"""Grab the J813 guest's screen over the m1n1 proxy and write a PNG.

    tools/aurora-screenshot.py                       # full frame
    tools/aurora-screenshot.py --step 4              # quarter scale, 4x faster
    tools/aurora-screenshot.py --crop 0,0,1280,400   # just the top-left
    tools/aurora-screenshot.py -o /tmp/setup.png

Replaces photographing the laptop panel.  Works whenever a boot is live and the
hv control socket exists -- which, since AuroraDbg started passing
--m1n1-script for WinPE launches, is every boot rather than only preloaded
ones.

HOW IT WORKS.  run_guest owns the USB proxy for the life of a boot, so nothing
else may open it; the capture therefore runs INSIDE run_guest via
`abg hv eval`, and only the resulting PNG path comes back.  The real work is in
tools/aurora_fb_capture.py, imported by absolute path so the code stays
reviewable instead of being an escaped string blob.

The framebuffer address is not guessed.  m1n1 prints it at guest start:

    HV: fb: BGRA shadow at 0x10005280000 -> X2R10G10B10 scanout at ... (2560x1664)

and it is re-allocated per boot, so it is re-read from the newest boot log
every time rather than cached anywhere.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

LOG_DIR = Path.home() / "Library/Application Support/AuroraDbg/logs"
CAPTURE_MODULE = Path(__file__).resolve().with_name("aurora_fb_capture.py")

# "HV: fb: BGRA shadow at 0x10005280000 -> X2R10G10B10 scanout at 0x... (2560x1664)"
SHADOW_RE = re.compile(
    r"fb:\s*BGRA shadow at\s*(0x[0-9a-fA-F]+).*?\((\d+)x(\d+)\)")
# "fb init: 2560x1664 (30) [s=2560] @0x103e1e40000" -- s= is the pixel stride
FB_INIT_RE = re.compile(r"fb init:\s*(\d+)x(\d+)\s*\(\d+\)\s*\[s=(\d+)\]")
# "... [s=2560] @0x103e1e40000" -- the scanout the display controller reads.
FB_AT_RE = re.compile(r"fb init:.*?@(0x[0-9a-fA-F]+)")


def newest_boot_log() -> Path | None:
    try:
        logs = sorted(LOG_DIR.glob("boot-*.log"), key=lambda p: p.stat().st_mtime)
    except OSError:
        return None
    return logs[-1] if logs else None


def scanout_geometry(log: Path) -> dict:
    """The HARDWARE scanout: what the display controller sends to the panel.

    This is the lowest level available and the one to prefer. The buffer at
    `fb init: ... @ADDR` is what iBoot handed over and what everything
    afterwards draws into -- m1n1's own console, Mu's UEFI output, and (via
    m1n1's shadow->scanout converter) the guest. So it shows the screen whether
    or not a guest exists, which the HV shadow cannot do: that is allocated at
    guest start and gone the rest of the time.

    Format is 30bpp X2R10G10B10, four bytes per pixel, and `s=` is a PIXEL
    stride, so the byte stride is s*4.
    """
    text = log.read_text(errors="replace")
    init = None
    for init in FB_INIT_RE.finditer(text):
        pass
    if init is None:
        raise SystemExit(
            f"no 'fb init:' line in {log.name} -- m1n1 has not brought up the "
            f"display yet")
    at = None
    for at in FB_AT_RE.finditer(text):
        pass
    if at is None:
        raise SystemExit(f"no framebuffer address in {log.name}")
    return {"base": int(at.group(1), 16),
            "width": int(init.group(1)), "height": int(init.group(2)),
            "stride": int(init.group(3)) * 4, "format": "x2rgb10",
            "which": "scanout"}


def framebuffer_geometry(log: Path) -> dict:
    """Last shadow announcement in `log`, with the stride from fb init.

    Takes the LAST match: a single log can contain several guest starts (a
    chainload, then the guest proper), and only the most recent allocation is
    the one currently being scanned out.
    """
    text = log.read_text(errors="replace")
    shadow = None
    for shadow in SHADOW_RE.finditer(text):
        pass
    if shadow is None:
        raise SystemExit(
            f"no 'fb: BGRA shadow at' line in {log.name} -- either the guest "
            f"has not started yet, or this boot gave the guest the raw scanout "
            f"(m1n1 says so when the shadow allocation fails)")
    base = int(shadow.group(1), 16)
    width, height = int(shadow.group(2)), int(shadow.group(3))

    stride = width * 4
    init = None
    for init in FB_INIT_RE.finditer(text):
        pass
    if init is not None and int(init.group(1)) == width:
        stride = int(init.group(3)) * 4
    return {"base": base, "width": width, "height": height,
            "stride": stride, "format": "bgra", "which": "shadow"}


def proxy_owner_is_guest(abg: str) -> bool:
    """True when a run_guest owns the USB proxy, so reads must go via the HV.

    With no guest, the daemon holds the resident proxy itself and `abg m1n1
    eval` can read memory WITHOUT touching the hypervisor at all -- which is
    the only way a screenshot works in m1n1 console mode, between boots, or
    while Mu is still running.
    """
    try:
        completed = subprocess.run([abg, "m1n1", "status"],
                                   capture_output=True, text=True, timeout=30)
        state = json.loads(completed.stdout)
        return bool(state.get("external_owners"))
    except Exception:
        return True  # assume the risky case


def resume_guest(abg: str) -> None:
    """Best-effort un-pause. See the comment at the call site."""
    for verb in (["hv", "continue"], ["hv", "eval", "hv.cont()"]):
        try:
            subprocess.run([abg] + verb, capture_output=True, text=True,
                           timeout=30)
        except Exception:
            pass


def capture(abg: str, geom: dict, out: Path, step: int, crop, timeout: float):
    # The summary comes back through STDOUT, not the eval's value: hv_control
    # runs multi-statement code with exec(), which discards the value and
    # reports only what the code printed.
    payload = f"""
import importlib.util as _ilu, json as _json
_spec = _ilu.spec_from_file_location("aurora_fb_capture", {str(CAPTURE_MODULE)!r})
_mod = _ilu.module_from_spec(_spec)
_spec.loader.exec_module(_mod)
print(_json.dumps(_mod.capture(
    iface, {geom['base']}, {geom['width']}, {geom['height']}, {geom['stride']},
    {str(out)!r}, step={step}, crop={crop!r}, fmt={geom['format']!r})))
"""
    via_guest = proxy_owner_is_guest(abg)
    # Only `hv eval` takes --timeout; `m1n1 eval` rejects it outright. The
    # wall-clock guard below covers both regardless.
    verb = (["hv", "eval", "--timeout", str(timeout)] if via_guest
            else ["m1n1", "eval"])
    # A HARD WALL-CLOCK LIMIT, AND ALWAYS RESUME.
    #
    # This is the bug that froze the guest on 2026-08-12: an `abg hv eval`
    # that outlived its caller was abandoned mid-call, so AuroraDbg's
    # transient-hv-call contract never reached its `continue`, and the guest sat
    # paused at EL2 with "HV: User interrupt" as the last log line. `hv continue`
    # then refused it -- "hypervisor did not enter a controllable pause" --
    # because the pause no longer belonged to the control adapter, and only a
    # VDM reboot got the machine back.
    #
    # So: never let the subprocess outlive us, and on ANY failure of a
    # guest-path read, try to resume before returning. A screenshot tool must
    # not be able to wedge the thing it is looking at.
    try:
        completed = subprocess.run(
            [abg] + verb + [payload],
            capture_output=True, text=True, timeout=timeout + 30,
        )
    except subprocess.TimeoutExpired:
        if via_guest:
            resume_guest(abg)
        raise SystemExit(
            f"capture timed out after {timeout + 30:.0f}s; "
            f"{'resumed the guest' if via_guest else 'no guest to resume'}")
    if completed.returncode != 0:
        if via_guest:
            resume_guest(abg)
        sys.stderr.write(completed.stdout + completed.stderr)
        raise SystemExit(f"abg {' '.join(verb)} failed ({completed.returncode})")
    try:
        reply = json.loads(completed.stdout)
    except json.JSONDecodeError:
        return completed.stdout
    captured = (reply.get("output") or "").strip()
    if not captured:
        raise SystemExit(
            "capture produced no summary; the eval returned "
            f"{reply!r} -- is a guest running?")
    return captured


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--output", type=Path,
                    help="PNG path (default: timestamped in the log directory)")
    ap.add_argument("--step", type=int, default=1,
                    help="decimate by N in both axes; transfers 1/N of the "
                         "bytes, so this is the speed knob (default 1)")
    ap.add_argument("--crop", help="x,y,w,h in source pixels, read before "
                                   "decimation")
    ap.add_argument("--abg", default=os.environ.get("ABG", "abg"),
                    help="path to the abg CLI")
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--log", type=Path, help="boot log to read geometry from")
    ap.add_argument("--incremental", action="store_true",
                    help="use m1n1's change detector: read only the tiles that "
                         "changed. Needs an m1n1 with src/fb_capture.c. This is "
                         "the mode that does not stall a running guest")
    ap.add_argument("--scan-rows", type=int, default=0,
                    help="with --incremental, drive N tile rows of detection "
                         "first; needed only when no guest is running, because "
                         "the HV otherwise advances it from its own exits")
    ap.add_argument("--owner", choices=("auto", "resident", "guest"),
                    default="auto",
                    help="who owns the USB proxy. auto (default) asks the "
                         "daemon, which costs a subprocess; pass it explicitly "
                         "from a sampler that already knows")
    ap.add_argument("--source", choices=("scanout", "shadow", "auto"),
                    default="scanout",
                    help="scanout (default) is the hardware framebuffer and "
                         "works with or without a guest -- m1n1 console, Mu, "
                         "Apple logo, Windows. shadow is the guest's own BGRA "
                         "buffer and only exists while a guest is running. "
                         "auto follows whichever surface the target is "
                         "hashing, which is the only correct choice for "
                         "--incremental across a guest start: m1n1 switches to "
                         "hashing the shadow the moment one exists, and "
                         "diffing shadow hashes against scanout pixels goes "
                         "stale for as long as the converter lags")
    args = ap.parse_args()

    if args.incremental:
        # Geometry comes from the target's own descriptor, not the boot log.
        payload = f"""
import importlib.util as _ilu, json as _json
_spec = _ilu.spec_from_file_location("aurora_fb_capture", {str(CAPTURE_MODULE)!r})
_mod = _ilu.module_from_spec(_spec)
_spec.loader.exec_module(_mod)
print(_json.dumps(_mod.capture_incremental_cached(
    iface, p, {str(args.output or (LOG_DIR / "screen-live.png"))!r},
    want={args.source!r}, scan_rows={args.scan_rows})))
"""
        out = args.output or (LOG_DIR / "screen-live.png")
        out.parent.mkdir(parents=True, exist_ok=True)
        # The probe is an entire extra `abg` subprocess (~0.07 s) to answer a
        # question that changes only when a guest starts or exits, so a caller
        # in a loop should answer it once itself rather than per frame.
        via_guest = (proxy_owner_is_guest(args.abg) if args.owner == "auto"
                     else args.owner == "guest")
        verb = (["hv", "eval", "--timeout", str(args.timeout)] if via_guest
                else ["m1n1", "eval"])
        try:
            completed = subprocess.run([args.abg] + verb + [payload],
                                       capture_output=True, text=True,
                                       timeout=args.timeout + 30)
        except subprocess.TimeoutExpired:
            if via_guest:
                resume_guest(args.abg)
            raise SystemExit("incremental capture timed out")
        if completed.returncode != 0:
            if via_guest:
                resume_guest(args.abg)
            sys.stderr.write(completed.stdout + completed.stderr)
            raise SystemExit("incremental capture failed")
        reply = json.loads(completed.stdout)
        print((reply.get("output") or "").strip())
        print(out)
        return 0

    log = args.log or newest_boot_log()
    if log is None:
        raise SystemExit(f"no boot-*.log in {LOG_DIR}")
    if args.source == "auto":
        # This path takes geometry from the boot log, which names both
        # surfaces but cannot say which one the target is hashing -- only the
        # descriptor knows that, and only --incremental reads it.
        raise SystemExit("--source auto needs --incremental; "
                         "pick scanout or shadow explicitly for a full frame")
    geom = (scanout_geometry(log) if args.source == "scanout"
            else framebuffer_geometry(log))

    crop = None
    if args.crop:
        try:
            crop = tuple(int(v) for v in args.crop.split(","))
        except ValueError:
            raise SystemExit("--crop wants four integers: x,y,w,h")
        if len(crop) != 4:
            raise SystemExit("--crop wants four integers: x,y,w,h")

    out = args.output or (
        LOG_DIR / f"screen-{time.strftime('%Y%m%d-%H%M%S')}.png")
    out.parent.mkdir(parents=True, exist_ok=True)

    print(f"{geom['which']} {geom['width']}x{geom['height']} @ {geom['base']:#x} "
          f"stride {geom['stride']} {geom['format']} from {log.name}",
          file=sys.stderr)
    stdout = capture(args.abg, geom, out, args.step, crop, args.timeout)
    try:
        print(json.dumps(json.loads(stdout), indent=2))
    except json.JSONDecodeError:
        print(stdout.strip())
    print(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
