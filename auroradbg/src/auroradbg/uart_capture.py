"""Reconnect-safe raw serial capture for firmware bring-up."""

from __future__ import annotations

import argparse
import os
import signal
import threading
import time
from pathlib import Path
from typing import BinaryIO, Callable


EventHandler = Callable[[str, str], None]


class ReconnectingUartCapture:
    """Drain a serial endpoint and reopen it after USB re-enumeration."""

    def __init__(
        self,
        device: str,
        *,
        baudrate: int = 500_000,
        poll_seconds: float = 0.2,
        read_timeout: float = 0.1,
        serial_factory=None,
        path_exists: Callable[[str], bool] | None = None,
        on_event: EventHandler | None = None,
    ) -> None:
        self.device = device
        self.baudrate = baudrate
        self.poll_seconds = poll_seconds
        self.read_timeout = read_timeout
        self.serial_factory = serial_factory
        self.path_exists = path_exists or (lambda value: Path(value).exists())
        self.on_event = on_event
        self.port = None

    def _event(self, state: str, detail: str = "") -> None:
        if self.on_event is not None:
            self.on_event(state, detail)

    def _open(self) -> bool:
        if self.port is not None:
            return True
        if not self.path_exists(self.device):
            return False
        try:
            if self.serial_factory is None:
                import serial

                factory = serial.Serial
            else:
                factory = self.serial_factory
            self.port = factory(
                self.device,
                self.baudrate,
                timeout=self.read_timeout,
                write_timeout=1.0,
            )
            self._event("connected", self.device)
            return True
        except Exception as exc:
            self.port = None
            self._event("open-error", f"{type(exc).__name__}: {exc}")
            return False

    def _close(self, detail: str = "") -> None:
        port, self.port = self.port, None
        if port is not None:
            try:
                port.close()
            except Exception:
                pass
            self._event("disconnected", detail)

    def run(self, sink: BinaryIO, stop: threading.Event) -> None:
        try:
            while not stop.is_set():
                if not self._open():
                    stop.wait(self.poll_seconds)
                    continue
                try:
                    available = int(getattr(self.port, "in_waiting", 0))
                    raw = self.port.read(max(1, min(65_536, available)))
                except Exception as exc:
                    self._close(f"{type(exc).__name__}: {exc}")
                    stop.wait(self.poll_seconds)
                    continue
                if raw:
                    sink.write(raw)
                    sink.flush()
        finally:
            self._close("capture stopped")


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Capture a firmware UART across USB disconnect/reconnect cycles."
    )
    parser.add_argument("--device", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--ready-file", type=Path)
    parser.add_argument("--baudrate", type=int, default=500_000)
    parser.add_argument("--poll-seconds", type=float, default=0.2)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    stop = threading.Event()
    ready_written = False

    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.ready_file:
        args.ready_file.parent.mkdir(parents=True, exist_ok=True)
        args.ready_file.unlink(missing_ok=True)

    def handle_signal(_signum, _frame) -> None:
        stop.set()

    def report(state: str, detail: str) -> None:
        nonlocal ready_written
        stamp = time.strftime("%Y-%m-%dT%H:%M:%S")
        print(f"[{stamp}] {state}: {detail}", flush=True)
        if state == "connected" and args.ready_file and not ready_written:
            args.ready_file.write_text(f"{os.getpid()}\n", encoding="ascii")
            ready_written = True

    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)
    capture = ReconnectingUartCapture(
        args.device,
        baudrate=args.baudrate,
        poll_seconds=args.poll_seconds,
        on_event=report,
    )
    with args.output.open("ab", buffering=0) as sink:
        capture.run(sink, stop)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
