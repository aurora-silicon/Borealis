# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import subprocess
from dataclasses import dataclass


@dataclass(frozen=True, slots=True)
class ProcessInfo:
    pid: int
    command: str


def matching_processes(pattern: str) -> list[ProcessInfo]:
    """Read process state without opening or probing a hardware endpoint."""
    completed = subprocess.run(
        # macOS pgrep's -a means "include ancestors", not Linux's
        # "full command line". -f matches the full line and -l prints it.
        ["/usr/bin/pgrep", "-fl", pattern],
        check=False,
        capture_output=True,
        text=True,
    )
    found: list[ProcessInfo] = []
    for line in completed.stdout.splitlines():
        pid_text, _, command = line.strip().partition(" ")
        if pid_text.isdigit():
            found.append(ProcessInfo(int(pid_text), command))
    return found


def external_proxy_owners() -> list[ProcessInfo]:
    return matching_processes(r"proxyclient/tools/run_guest.py|proxyclient/tools/chainload.py")


def external_vuart_owners() -> list[ProcessInfo]:
    return matching_processes(r"tools/serial/ntasid.py|[A-Za-z0-9._-]*mu-uart")
