from __future__ import annotations

import argparse
import os
import select
import time
from pathlib import Path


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


def wait_for_cycle(path: Path, previous: str | None, timeout: float) -> str:
    cycle = DeviceCycle(previous)
    current = device_identity(path)
    if cycle.observe(current):
        return current  # type: ignore[return-value]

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
    deadline = time.monotonic() + timeout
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
                return current  # type: ignore[return-value]
    finally:
        queue.close()
        os.close(directory_fd)


def wait_for_presence(path: Path, timeout: float) -> str:
    current = device_identity(path)
    if current is not None:
        return current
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
    deadline = time.monotonic() + timeout
    try:
        queue.control([event], 0, 0)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"{path} did not appear within {timeout:g}s")
            queue.control(None, 1, remaining)
            current = device_identity(path)
            if current is not None:
                return current
    finally:
        queue.close()
        os.close(directory_fd)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="wait for one USB serial device cycle")
    parser.add_argument("path", type=Path)
    parser.add_argument("--previous")
    parser.add_argument("--present", action="store_true")
    parser.add_argument("--timeout", type=float, default=90)
    args = parser.parse_args(argv)
    if args.present:
        identity = wait_for_presence(args.path, args.timeout)
        action = "present"
    else:
        identity = wait_for_cycle(args.path, args.previous, args.timeout)
        action = "re-enumerated"
    print(f"device {action}: {args.path} ({identity})", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
