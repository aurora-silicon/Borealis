# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import argparse
import os
import select
import time
from pathlib import Path


# A node appearing is not the same as a node being usable.
#
# MEASURED 2026-08-06: three consecutive `abg boot windows` runs failed
# identically. `wait_for_cycle()` printed "device re-enumerated", and
# chainload.py's very next serial.open() raised
# `[Errno 2] could not open port /dev/cu.usbmodemT7M9M4HG121`. The node was
# gone again by the time it was opened.
#
# The cause is that the proxy is a *composite* CDC device: its interfaces are
# published separately, so /dev can gain the node, drop it, and republish it
# with a fresh inode while enumeration is still completing. Returning on first
# sight hands the caller a path that vanishes under the next syscall.
#
# launch-windows.sh already states the principle for the departing node --
# "A path existing is not enough: immediately reopening the old node races USB
# teardown" -- but applied it only to the node going away. The node coming
# back needs the same rule, which is what this settle window enforces.
DEFAULT_SETTLE = 0.75
_POLL_INTERVAL = 0.05


def device_identity(path: Path) -> str | None:
    try:
        stat = path.stat()
    except FileNotFoundError:
        return None
    return f"{stat.st_dev}:{stat.st_ino}:{stat.st_rdev}"


class DeviceCycle:
    """Recognize departure/re-enumeration without assuming a duration."""

    def __init__(self, previous: str | None):
        self.previous = previous
        self.departed = previous is None

    def observe(self, current: str | None) -> bool:
        if current is None:
            self.departed = True
            return False
        if self.previous is not None and current != self.previous:
            self.departed = True
        return self.departed


def settled_identity(
    path: Path, candidate: str, settle: float, deadline: float
) -> str | None:
    """Return `candidate` iff it is still the identity `settle` seconds later.

    Returns None if the node disappears or is republished under a new inode
    within the window, which means the caller must keep waiting rather than
    open a path that is still churning.
    """
    if settle <= 0:
        return candidate
    end = time.monotonic() + settle
    while time.monotonic() < end:
        if time.monotonic() >= deadline:
            # The overall wait is out of budget. Report what we last saw
            # rather than silently claiming a stability we did not observe.
            return candidate if device_identity(path) == candidate else None
        time.sleep(_POLL_INTERVAL)
        if device_identity(path) != candidate:
            return None
    return candidate


def wait_for_cycle(
    path: Path, previous: str | None, timeout: float, settle: float = DEFAULT_SETTLE
) -> str:
    cycle = DeviceCycle(previous)
    deadline = time.monotonic() + timeout

    current = device_identity(path)
    if cycle.observe(current):
        stable = settled_identity(path, current, settle, deadline)  # type: ignore[arg-type]
        if stable is not None:
            return stable

    if not hasattr(select, "kqueue"):
        raise RuntimeError("device-cycle wait requires kqueue")
    directory_fd = os.open(path.parent, os.O_RDONLY)
    queue = select.kqueue()
    event = select.kevent(
        directory_fd,
        filter=select.KQ_FILTER_VNODE,
        flags=select.KQ_EV_ADD | select.KQ_EV_CLEAR,
        fflags=(
            select.KQ_NOTE_WRITE
            | select.KQ_NOTE_EXTEND
            | select.KQ_NOTE_ATTRIB
            | select.KQ_NOTE_RENAME
            | select.KQ_NOTE_DELETE
        ),
    )
    try:
        queue.control([event], 0, 0)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(
                    f"{path} did not complete a USB departure/re-enumeration "
                    f"cycle within {timeout:g}s"
                )
            queue.control(None, 1, remaining)
            current = device_identity(path)
            if cycle.observe(current):
                stable = settled_identity(path, current, settle, deadline)  # type: ignore[arg-type]
                if stable is not None:
                    return stable
    finally:
        queue.close()
        os.close(directory_fd)


def wait_for_presence(
    path: Path, timeout: float, settle: float = DEFAULT_SETTLE
) -> str:
    deadline = time.monotonic() + timeout

    current = device_identity(path)
    if current is not None:
        stable = settled_identity(path, current, settle, deadline)
        if stable is not None:
            return stable

    if not hasattr(select, "kqueue"):
        raise RuntimeError("device-presence wait requires kqueue")
    directory_fd = os.open(path.parent, os.O_RDONLY)
    queue = select.kqueue()
    event = select.kevent(
        directory_fd,
        filter=select.KQ_FILTER_VNODE,
        flags=select.KQ_EV_ADD | select.KQ_EV_CLEAR,
        fflags=select.KQ_NOTE_WRITE | select.KQ_NOTE_EXTEND | select.KQ_NOTE_ATTRIB,
    )
    try:
        queue.control([event], 0, 0)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"{path} did not appear within {timeout:g}s")
            queue.control(None, 1, remaining)
            current = device_identity(path)
            if current is not None:
                stable = settled_identity(path, current, settle, deadline)
                if stable is not None:
                    return stable
    finally:
        queue.close()
        os.close(directory_fd)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="wait for one USB serial device cycle")
    parser.add_argument("path", type=Path)
    parser.add_argument("--previous")
    parser.add_argument("--present", action="store_true")
    parser.add_argument("--timeout", type=float, default=90)
    parser.add_argument(
        "--settle",
        type=float,
        default=DEFAULT_SETTLE,
        help=(
            "seconds the node must remain present under one inode before it is "
            "reported (0 restores the pre-2026-08-06 first-sight behaviour)"
        ),
    )
    args = parser.parse_args(argv)
    if args.present:
        identity = wait_for_presence(args.path, args.timeout, args.settle)
        action = "present"
    else:
        identity = wait_for_cycle(
            args.path, args.previous, args.timeout, args.settle
        )
        action = "re-enumerated"
    print(f"device {action}: {args.path} ({identity})", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
