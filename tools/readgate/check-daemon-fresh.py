#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Refuse to launch against an ABG daemon running stale source.

    abg --compact status | check-daemon-fresh.py

Its own file, not an inline `python3 -c` in the launcher. The inline version
carried escaped double quotes inside an f-string inside a single-quoted shell
heredoc, which Python parsed as a line-continuation error -- so the check
crashed instead of running. It failed closed, which is the right polarity and
is why nothing booted, but a guard that has only ever aborted is not a guard
that has ever been tested.

It was never exercised because the only way I had run the launcher was without
the slot grant, which exits at the grant check several lines earlier. A check
downstream of an earlier refusal can sit broken indefinitely.
"""
import json
import sys


def main() -> int:
    try:
        status = json.load(sys.stdin)
    except ValueError as exc:
        print("REFUSING: could not parse `abg status` output: %s" % exc,
              file=sys.stderr)
        return 4

    service = status.get("service") or {}
    loaded = service.get("loaded_source")
    current = service.get("current_source")

    if not loaded or not current:
        print("REFUSING: `abg status` reported no source hashes; cannot prove "
              "the daemon is current", file=sys.stderr)
        return 4

    problems = []
    if loaded != current:
        problems.append("  loaded  %s\n  current %s" % (loaded, current))
    if service.get("reload_pending"):
        problems.append("  reload_pending is true")
    refused = service.get("reload_refused")
    if refused:
        problems.append("  reload_refused: %r" % (refused,))

    if problems:
        print("REFUSING: the ABG daemon is not running current source.",
              file=sys.stderr)
        print("\n".join(problems), file=sys.stderr)
        print("  Retire it with: abg boot validate --profile internal-storage",
              file=sys.stderr)
        return 4

    print("  OK daemon source matches (pid %s)" % service.get("pid"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
