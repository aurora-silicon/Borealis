# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import json
import threading
import time
from collections import deque
from pathlib import Path
from typing import Any


class EventJournal:
    """Bounded persistent lifecycle journal with event-driven long polling."""

    def __init__(self, state_dir: Path, *, max_bytes: int = 64 * 1024 * 1024, backups: int = 3):
        self.path = state_dir / "logs" / "events.jsonl"
        self.max_bytes = max_bytes
        self.backups = backups
        self._condition = threading.Condition()
        self._closing = False
        self._recent: deque[dict[str, Any]] = deque(maxlen=20_000)
        self._next_id = 1
        self._load()

    def _paths_oldest_first(self) -> list[Path]:
        return [self.path.with_name(f"events.{index}.jsonl") for index in range(self.backups, 0, -1)] + [self.path]

    def _load(self) -> None:
        for path in self._paths_oldest_first():
            if not path.is_file():
                continue
            try:
                with path.open("r", encoding="utf-8", errors="replace") as stream:
                    for line in stream:
                        try:
                            event = json.loads(line)
                        except json.JSONDecodeError:
                            continue
                        if isinstance(event, dict) and isinstance(event.get("id"), int):
                            self._recent.append(event)
                            self._next_id = max(self._next_id, event["id"] + 1)
            except OSError:
                continue

    def _rotate(self, incoming: int) -> None:
        if not self.path.exists() or self.path.stat().st_size + incoming <= self.max_bytes:
            return
        oldest = self.path.with_name(f"events.{self.backups}.jsonl")
        oldest.unlink(missing_ok=True)
        for index in range(self.backups - 1, 0, -1):
            source = self.path.with_name(f"events.{index}.jsonl")
            if source.exists():
                source.replace(self.path.with_name(f"events.{index + 1}.jsonl"))
        self.path.replace(self.path.with_name("events.1.jsonl"))

    def publish(self, kind: str, data: dict[str, Any] | None = None, *, level: str = "info") -> dict[str, Any]:
        with self._condition:
            event = {
                "id": self._next_id,
                "time": time.time(),
                "kind": kind,
                "level": level,
                "data": data or {},
            }
            self._next_id += 1
            wire = (json.dumps(event, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")
            self.path.parent.mkdir(parents=True, exist_ok=True)
            self._rotate(len(wire))
            with self.path.open("ab", buffering=0) as stream:
                stream.write(wire)
            self._recent.append(event)
            self._condition.notify_all()
            return event

    def query(
        self,
        *,
        after: int = 0,
        limit: int = 1000,
        wait: float = 0,
        kinds: list[str] | None = None,
    ) -> dict[str, Any]:
        if limit < 1 or limit > 10_000:
            raise ValueError("event limit must be between 1 and 10000")
        if wait < 0 or wait > 60:
            raise ValueError("event wait must be between 0 and 60 seconds")
        selected = set(kinds or [])
        deadline = time.monotonic() + wait
        with self._condition:
            while True:
                events = [
                    event for event in self._recent
                    if event["id"] > after and (not selected or event["kind"] in selected)
                ][:limit]
                if events or wait == 0 or self._closing:
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                self._condition.wait(remaining)
            latest = self._next_id - 1
            return {
                "events": events,
                "latest": latest,
                "path": str(self.path),
                "rotated_paths": [str(path) for path in self._paths_oldest_first() if path.exists()],
            }

    def close(self) -> None:
        """Wake long-poll RPCs so daemon retirement never waits their deadline."""
        with self._condition:
            self._closing = True
            self._condition.notify_all()

    def status(self) -> dict[str, Any]:
        with self._condition:
            return {
                "latest": self._next_id - 1,
                "path": str(self.path),
                "max_bytes": self.max_bytes,
                "backups": self.backups,
                "retained_in_memory": len(self._recent),
            }

    def tail(self, *, limit: int = 100, kinds: list[str] | None = None) -> dict[str, Any]:
        if limit < 1 or limit > 10_000:
            raise ValueError("log line limit must be between 1 and 10000")
        selected = set(kinds or [])
        with self._condition:
            events = [
                event for event in self._recent
                if not selected or event["kind"] in selected
            ][-limit:]
            return {
                "events": events,
                "latest": self._next_id - 1,
                "path": str(self.path),
            }
