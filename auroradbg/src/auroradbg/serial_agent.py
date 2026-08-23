# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import base64
import hashlib
import hmac
import os
import queue
import re
import socket
import threading
import time
import zlib
from pathlib import Path, PureWindowsPath

from .config import Config
from .errors import BusyError, NotConnectedError
from .processes import external_vuart_owners


class RequestCrcError(IOError):
    """The guest explicitly rejected a corrupted host request frame."""


class AgentRequestTimeout(TimeoutError):
    """A bounded request expired, retaining whether the guest ACKed it."""

    def __init__(self, message: str, *, acknowledged: bool):
        super().__init__(message)
        self.acknowledged = acknowledged


def _crc32(text: str) -> str:
    return "%08x" % zlib.crc32(text.encode("ascii"))


def _b64(value: str | bytes) -> str:
    if isinstance(value, str):
        value = value.encode("utf-8")
    return base64.b64encode(value).decode("ascii")


class SerialAgentManager:
    """Continuously drain the Windows/Mu vUART and multiplex reliable requests."""

    def __init__(self, config: Config, *, events=None, on_ready=None):
        self.config = config
        self.events = events
        self.on_ready = on_ready
        self.port = None
        self.connected_at: float | None = None
        self.agent_ready: tuple[float, str] | None = None
        self.winpe_ready: tuple[float, str] | None = None
        self._winpe_session: str | None = None
        self.clock_sync: tuple[float, str] | None = None
        self.clock_sync_error: str | None = None
        self.last_error: str | None = None
        self.mode = "agent"
        self._seq = 0
        self._agent_generation = 0
        self._write_lock = threading.Lock()
        self._request_lock = threading.Lock()
        self._active_request_lock = threading.Lock()
        self._active_request: tuple[int, str, float] | None = None
        self._waiters_lock = threading.Lock()
        self._waiters: dict[int, queue.Queue[str]] = {}
        self._expired_requests: set[int] = set()
        self._blocked_request: tuple[int, str, float] | None = None
        self._recovery_lock = threading.Lock()
        self._recovery_active = False
        self._channel_changed = threading.Condition()
        self._last_agent_banner: str | None = None
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._console = None
        self._kd: KdBridge | None = None

    @property
    def console_path(self) -> Path:
        return self.config.state_dir / "logs" / "serial-console.log"

    def start(self) -> None:
        if self._thread is not None:
            return
        self.console_path.parent.mkdir(parents=True, exist_ok=True)
        self._console = self.console_path.open("a", buffering=1, encoding="utf-8", errors="replace")
        self._thread = threading.Thread(target=self._loop, name="vuart-owner", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._kd:
            self._kd.stop()
        self._close_port()
        if self._thread:
            self._thread.join(timeout=2)
        if self._console:
            self._console.close()

    def _open_port(self) -> bool:
        if self.port is not None:
            return True
        self.config.refresh_unresolved_serial_pair()
        if not Path(self.config.vuart_device).exists():
            return False
        owners = [p for p in external_vuart_owners() if p.pid != os.getpid()]
        if owners:
            self.last_error = f"external vUART owner pid(s): {', '.join(str(p.pid) for p in owners)}"
            return False
        try:
            import serial
            # Do not let flow control or a vanished guest pin the daemon in a
            # host write before the logical request deadline can even start.
            self.port = serial.Serial(
                self.config.vuart_device,
                115200,
                timeout=0.2,
                write_timeout=5.0,
            )
            self.connected_at = time.time()
            self.last_error = None
            if self.events:
                self.events.publish("windows.serial.connected", {"device": self.config.vuart_device})
            return True
        except Exception as exc:
            self.last_error = f"{type(exc).__name__}: {exc}"
            self.port = None
            return False

    def _close_port(self) -> None:
        port, self.port = self.port, None
        was_connected = self.connected_at is not None
        self.connected_at = None
        self.mark_guest_unavailable("serial-disconnected")
        if port:
            try:
                port.close()
            except Exception:
                pass
        if was_connected and self.events:
            self.events.publish("windows.serial.disconnected", {"device": self.config.vuart_device})

    def _loop(self) -> None:
        while not self._stop.is_set():
            if not self._open_port():
                self._stop.wait(self.config.serial_poll_seconds)
                continue
            try:
                # KD is a packet protocol, not a text stream.  A newline is
                # neither required nor meaningful, and readline() can hold a
                # complete packet until its timeout (or accidentally join
                # multiple packets).  Drain whatever bytes are available and
                # forward them unchanged while the exclusive bridge owns the
                # vUART.  The agent mode keeps its line framing below.
                if self.mode == "kd":
                    available = getattr(self.port, "in_waiting", 0)
                    raw = self.port.read(max(1, int(available)))
                else:
                    raw = self.port.readline()
            except Exception as exc:
                self.last_error = f"{type(exc).__name__}: {exc}"
                self._close_port()
                continue
            if not raw:
                continue
            if self.mode == "kd":
                if self._kd:
                    self._kd.from_target(raw)
                continue
            self._route_line(raw)

    def _route_line(self, raw: bytes) -> None:
        line = raw.decode("utf-8", "replace").strip()
        if not line:
            return
        if line.startswith("READY2|"):
            fields = line.split("|")
            if (
                len(fields) == 6
                and re.fullmatch(r"[0-9a-f]{32}", fields[1])
                and fields[2].startswith("aurora-winpe-")
            ):
                self._winpe_session = fields[1]
                self.winpe_ready = (time.time(), line)
                self.agent_ready = None
                with self._active_request_lock:
                    self._blocked_request = None
                with self._waiters_lock:
                    self._expired_requests.clear()
                with self._channel_changed:
                    self._channel_changed.notify_all()
                if self.events:
                    self.events.publish(
                        "windows.recovery.ready", {"banner": line}
                    )
                self._console.write(
                    f"*** {time.strftime('%H:%M:%S')} {line}\n"
                )
                return
        if line.startswith(("ACK2|", "RSP2|", "DONE2|", "ERROR2|")):
            fields = line.split("|")
            try:
                seq = int(fields[2])
            except (IndexError, ValueError):
                return
            with self._waiters_lock:
                waiter = self._waiters.get(seq)
            if waiter:
                waiter.put(line)
            return
        if line.startswith(("ACK|", "RSP|", "ERR|")):
            fields = line.split("|")
            try:
                seq = int(fields[1])
            except (IndexError, ValueError):
                return
            if seq == 0 and line.startswith("RSP|0|"):
                try:
                    body = base64.b64decode(fields[4]).decode("utf-8", "replace")
                    if "AGENT READY" in body:
                        self.winpe_ready = None
                        self._winpe_session = None
                        self._agent_generation += 1
                        generation = self._agent_generation
                        self._last_agent_banner = body
                        # A supervisor restart is an authoritative recovery
                        # boundary: no request from the old agent process can
                        # still be executing.
                        with self._active_request_lock:
                            self._blocked_request = None
                        with self._waiters_lock:
                            self._expired_requests.clear()
                        self.agent_ready = (time.time(), body)
                        with self._channel_changed:
                            self._channel_changed.notify_all()
                        if self.events:
                            self.events.publish("windows.ready", {"banner": body})
                        if self.on_ready:
                            self.on_ready(body)
                        self._console.write(f"*** {time.strftime('%H:%M:%S')} {body}\n")
                        threading.Thread(
                            target=self._sync_clock, args=(generation,),
                            name="guest-clock-sync", daemon=True,
                        ).start()
                except Exception:
                    pass
            with self._waiters_lock:
                waiter = self._waiters.get(seq)
                expired = seq in self._expired_requests
                if expired and line.startswith(("RSP|", "ERR|")):
                    self._expired_requests.discard(seq)
            if waiter:
                waiter.put(line)
            elif expired and line.startswith(("RSP|", "ERR|")):
                self._schedule_recovery_probe()
                with self._active_request_lock:
                    if self._blocked_request and self._blocked_request[0] == seq:
                        self._blocked_request = None
                with self._channel_changed:
                    self._channel_changed.notify_all()
        else:
            self._console.write(line + "\n")
            if self.events:
                self.events.publish("uart.output", {"line": line})
            # Mu's firmware console is the ONLY place BDS/BootRamdiskHelperDxe
            # progress appears; the launcher PTY never carries it. Anything
            # watching for a lost RAM disk has to observe this stream.
            observer = getattr(self, "console_observer", None)
            if observer is not None:
                try:
                    observer(line)
                except Exception:
                    pass

    def _require_port(self):
        if self.mode != "agent":
            raise BusyError(f"vUART is in {self.mode!r} mode")
        if self.port is None:
            owners = external_vuart_owners()
            if owners:
                raise BusyError(f"vUART is externally owned by pid(s) {', '.join(str(p.pid) for p in owners)}")
            raise NotConnectedError("Windows vUART is not connected")
        return self.port

    def mark_guest_unavailable(self, reason: str) -> None:
        was_ready = self.agent_ready is not None or self.winpe_ready is not None
        self._agent_generation += 1
        self.agent_ready = None
        self.winpe_ready = None
        self._winpe_session = None
        self.clock_sync = None
        self.clock_sync_error = None
        if was_ready and self.events:
            self.events.publish("windows.unavailable", {"reason": reason})

    def _schedule_recovery_probe(self) -> None:
        with self._recovery_lock:
            if self._recovery_active or self._stop.is_set():
                return
            self._recovery_active = True
        threading.Thread(
            target=self._recovery_probe,
            name="guest-agent-recovery",
            daemon=True,
        ).start()

    def _recovery_probe(self) -> None:
        try:
            output = self.call(
                "PING", wait=10, idle=3, attempts=1,
                acquire_timeout=1, recovery=True,
            )
            banner = self._last_agent_banner or "AGENT READY (recovered)"
            with self._active_request_lock:
                self._blocked_request = None
            self.agent_ready = (time.time(), banner)
            self.last_error = None
            if self.events:
                self.events.publish(
                    "windows.recovered", {"output": output, "banner": banner}
                )
        except Exception as exc:
            self.last_error = f"{type(exc).__name__}: {exc}"
        finally:
            with self._recovery_lock:
                self._recovery_active = False
            with self._channel_changed:
                self._channel_changed.notify_all()

    def wait_for_recovery(self, sequence: int, timeout: float) -> bool:
        """Wait event-first for one acknowledged request and its probe to finish."""
        deadline = time.monotonic() + timeout
        with self._channel_changed:
            while True:
                with self._active_request_lock:
                    blocked = self._blocked_request
                with self._recovery_lock:
                    recovering = self._recovery_active
                if (blocked is None or blocked[0] != sequence) and not recovering:
                    return self.agent_ready is not None
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return False
                self._channel_changed.wait(remaining)

    @property
    def agent_generation(self) -> int:
        return self._agent_generation

    def wait_for_new_agent(self, generation: int, timeout: float) -> str:
        """Wait for a supervisor restart and return its authoritative banner."""
        deadline = time.monotonic() + timeout
        with self._channel_changed:
            while self._agent_generation <= generation or self.agent_ready is None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("updated Windows agent did not become ready")
                self._channel_changed.wait(remaining)
            return self.agent_ready[1]

    def _sync_clock(self, generation: int) -> None:
        # The guest has no usable battery-backed clock in this environment.
        # Set it after each agent start so SetupAPI, event-log, and host traces
        # can be correlated without manually estimating a time offset.
        if self._stop.wait(2.0) or generation != self._agent_generation:
            return
        stamp = time.strftime("%Y-%m-%d %H:%M:%S")
        try:
            output = self.call(
                "PS",
                f"Set-Date -Date '{stamp}' | Out-Null; "
                "(Get-Date).ToString('yyyy-MM-dd HH:mm:ss')",
                wait=60,
                idle=20,
            ).strip()
            if generation != self._agent_generation:
                return
            self.clock_sync = (time.time(), output)
            self.clock_sync_error = None
            self._console.write(f"*** {time.strftime('%H:%M:%S')} CLOCK SET -> {stamp} (guest {output})\n")
        except Exception as exc:
            self.clock_sync_error = f"{type(exc).__name__}: {exc}"
            self._console.write(f"*** {time.strftime('%H:%M:%S')} CLOCK SET FAILED: {exc!r}\n")

    def call(
        self, verb: str, payload: str = "", *, wait=60.0, idle=15.0,
        attempts=4, acquire_timeout=1.0, recovery=False,
    ) -> str:
        if not self.config.serial_agent_enabled:
            # The guest's serial driver is deliberately disabled, so nothing
            # will ever answer a REQ frame.  Waiting out `wait`/`idle` and then
            # retrying `attempts` times turns that into tens of seconds of
            # dead time per call, repeated for every probe the daemon makes.
            # Say so immediately instead.
            raise NotConnectedError(
                "the Windows serial agent is disabled (AURORADBG_SERIAL_AGENT=0): "
                "the guest's serial driver is off, so no request can be answered. "
                "Use ssh for guest commands and `abg hv call debug ...` for guest "
                "state."
            )
        if not recovery:
            with self._active_request_lock:
                blocked = self._blocked_request
            if blocked:
                blocked_seq, blocked_verb, started = blocked
                raise BusyError(
                    f"serial request {blocked_seq} ({blocked_verb}) timed out after ACK "
                    f"and is still finishing in the guest ({time.monotonic() - started:.1f}s); "
                    "ABG will probe and recover the channel when its completion arrives"
                )
            with self._recovery_lock:
                recovering = self._recovery_active
            if recovering:
                raise BusyError("the Windows serial channel is being recovered; retry shortly")
        if not self._request_lock.acquire(timeout=acquire_timeout):
            with self._active_request_lock:
                active = self._active_request
            detail = "another guest request is active"
            if active:
                active_seq, active_verb, started = active
                detail = (
                    f"serial request {active_seq} ({active_verb}) has been active "
                    f"for {time.monotonic() - started:.1f}s"
                )
            raise BusyError(detail)
        last: Exception | None = None
        waiter: queue.Queue[str] = queue.Queue()
        with self._write_lock:
            self._seq += 1
            seq = self._seq
        with self._active_request_lock:
            self._active_request = (seq, verb.upper(), time.monotonic())
        with self._waiters_lock:
            self._waiters[seq] = waiter
        encoded = _b64(payload) if payload else ""
        frame = f"REQ|{seq}|{verb.upper()}|1|1|{encoded}|{_crc32(encoded)}\r\n".encode("ascii")
        try:
            for attempt in range(attempts):
                with self._write_lock:
                    port = self._require_port()
                    try:
                        for offset in range(0, len(frame), 96):
                            chunk = frame[offset:offset + 96]
                            written = port.write(chunk)
                            if written != len(chunk):
                                raise IOError(
                                    "short Windows vUART write: "
                                    f"{written}/{len(chunk)} bytes"
                                )
                            port.flush()
                            if len(frame) > 96:
                                time.sleep(0.012)
                    except Exception:
                        self._close_port()
                        raise
                try:
                    result = self._await(waiter, seq, wait, idle)
                    last = None
                    self.last_error = None
                    if verb.upper() == "PING" and self.agent_ready is None:
                        self.agent_ready = (
                            time.time(),
                            self._last_agent_banner or "AGENT READY (recovered)",
                        )
                    return result
                except RuntimeError:
                    # A framed ERR is a completed logical request, not a
                    # transport failure; replaying it cannot improve it.
                    raise
                except AgentRequestTimeout as exc:
                    last = exc
                    # The guest is single-threaded. Once it ACKs, replaying
                    # only queues duplicates behind the same hung operation.
                    if exc.acknowledged:
                        break
                    # The guest may have completed the request and only lost
                    # its reply. Reuse the same sequence ID after leaving room
                    # for a late response; the deployed guest caches and
                    # replays completed logical requests.
                    if attempt + 1 < attempts:
                        self._stop.wait(2.0)
                except Exception as exc:
                    last = exc
                    if attempt + 1 < attempts:
                        self._stop.wait(2.0)
            raise last or TimeoutError("serial agent request failed")
        finally:
            with self._waiters_lock:
                self._waiters.pop(seq, None)
            if isinstance(last, AgentRequestTimeout):
                with self._waiters_lock:
                    self._expired_requests.add(seq)
                if last.acknowledged:
                    with self._active_request_lock:
                        self._blocked_request = (seq, verb.upper(), time.monotonic())
                    with self._channel_changed:
                        self._channel_changed.notify_all()
                self.last_error = f"{type(last).__name__}: {last}"
                if not recovery:
                    self.mark_guest_unavailable("serial-request-timeout")
            with self._active_request_lock:
                self._active_request = None
            self._request_lock.release()

    @staticmethod
    def _load_winpe_key(path: Path) -> bytes:
        path = path.expanduser().resolve(strict=True)
        info = path.stat()
        if not path.is_file():
            raise ValueError(f"WinPE recovery key is not a regular file: {path}")
        if info.st_mode & 0o077:
            raise PermissionError(
                f"WinPE recovery key permissions must be owner-only (chmod 600): {path}"
            )
        text = path.read_text(encoding="ascii").strip()
        if not re.fullmatch(r"[0-9a-fA-F]{64}", text):
            raise ValueError("WinPE recovery key must contain exactly 64 hex digits")
        return bytes.fromhex(text)

    @staticmethod
    def _winpe_tag(key: bytes, prefix: str) -> str:
        return hmac.new(key, prefix.encode("ascii"), hashlib.sha256).hexdigest()

    @classmethod
    def _verify_winpe_line(cls, key: bytes, line: str) -> list[str]:
        try:
            prefix, supplied = line.rsplit("|", 1)
        except ValueError as exc:
            raise IOError("malformed WinPE recovery response") from exc
        expected = cls._winpe_tag(key, prefix)
        if not hmac.compare_digest(expected, supplied):
            raise IOError("WinPE recovery response failed HMAC authentication")
        return prefix.split("|")

    def winpe_call(
        self, key_path: Path, verb: str, payload: str = "", *,
        timeout: float = 150.0,
    ) -> dict:
        """Run one authenticated command in the native WinPE recovery agent.

        The daemon remains the sole vUART owner. Output frames are drained as
        they arrive so neither the UART nor child-process pipes can deadlock;
        stdout and stderr remain distinct in the returned result.
        """
        verb = verb.upper()
        if verb not in {"PING", "INFO", "CMD", "PS"}:
            raise ValueError("WinPE recovery verb must be PING, INFO, CMD, or PS")
        key = self._load_winpe_key(Path(key_path))
        session = self._winpe_session
        if session is None or self.winpe_ready is None:
            raise NotConnectedError(
                "authenticated WinPE recovery agent has not announced READY2"
            )
        if not self._request_lock.acquire(timeout=1.0):
            raise BusyError("another guest request is active")
        waiter: queue.Queue[str] = queue.Queue()
        with self._write_lock:
            self._seq += 1
            seq = self._seq
        with self._active_request_lock:
            self._active_request = (seq, f"WINPE-{verb}", time.monotonic())
        with self._waiters_lock:
            self._waiters[seq] = waiter
        encoded = _b64(payload)
        pieces = [
            encoded[offset:offset + 512]
            for offset in range(0, len(encoded), 512)
        ] or [""]
        stdout = bytearray()
        stderr = bytearray()
        next_stream_index = 1
        started = time.monotonic()
        try:
            for index, piece in enumerate(pieces, 1):
                prefix = (
                    f"REQ2|{session}|{seq}|{verb}|{index}|{len(pieces)}|{piece}"
                )
                frame = (
                    f"{prefix}|{self._winpe_tag(key, prefix)}\r\n"
                ).encode("ascii")
                acknowledged = False
                for _attempt in range(3):
                    self._write_wire_frame(frame)
                    deadline = time.monotonic() + 10.0
                    while time.monotonic() < deadline:
                        try:
                            response = waiter.get(timeout=0.2)
                        except queue.Empty:
                            continue
                        fields = self._verify_winpe_line(key, response)
                        if fields[0] == "ERROR2":
                            message = base64.b64decode(fields[4]).decode(
                                "utf-8", "replace"
                            )
                            raise RuntimeError(f"{fields[3]}: {message}")
                        if (
                            fields[0] == "ACK2"
                            and fields[1] == session
                            and int(fields[2]) == seq
                            and int(fields[3]) == index
                        ):
                            acknowledged = True
                            break
                    if acknowledged:
                        break
                if not acknowledged:
                    raise AgentRequestTimeout(
                        f"WinPE request chunk {index}/{len(pieces)} was not acknowledged",
                        acknowledged=False,
                    )

            deadline = started + timeout
            while time.monotonic() < deadline:
                try:
                    response = waiter.get(timeout=0.2)
                except queue.Empty:
                    continue
                fields = self._verify_winpe_line(key, response)
                if fields[1] != session or int(fields[2]) != seq:
                    continue
                if fields[0] == "RSP2":
                    stream = fields[3]
                    stream_index = int(fields[4])
                    if stream_index != next_stream_index:
                        raise IOError(
                            "WinPE recovery stream frame gap: expected "
                            f"{next_stream_index}, got {stream_index}"
                        )
                    next_stream_index += 1
                    raw = base64.b64decode(fields[5], validate=True)
                    if stream == "OUT":
                        stdout.extend(raw)
                    elif stream == "ERR":
                        stderr.extend(raw)
                    else:
                        raise IOError(f"unknown WinPE recovery stream {stream!r}")
                    continue
                if fields[0] == "ERROR2":
                    message = base64.b64decode(fields[4]).decode(
                        "utf-8", "replace"
                    )
                    raise RuntimeError(f"{fields[3]}: {message}")
                if fields[0] == "DONE2":
                    replayed = fields[6] == "1"
                    output_bytes = int(fields[5])
                    if not replayed and output_bytes != len(stdout) + len(stderr):
                        raise IOError(
                            "WinPE recovery output length mismatch: "
                            f"received {len(stdout) + len(stderr)}, "
                            f"agent reported {output_bytes}"
                        )
                    return {
                        "stdout": stdout.decode("utf-8", "replace"),
                        "stderr": stderr.decode("utf-8", "replace"),
                        "exit_code": int(fields[3]),
                        "reason": fields[4],
                        "output_bytes": output_bytes,
                        "replayed": replayed,
                        "transport": "serial-winpe-authenticated",
                    }
            raise AgentRequestTimeout(
                f"authenticated WinPE request {seq} did not finish within {timeout}s",
                acknowledged=True,
            )
        finally:
            with self._waiters_lock:
                self._waiters.pop(seq, None)
            with self._active_request_lock:
                self._active_request = None
            self._request_lock.release()

    def _await(self, waiter, seq: int, wait: float, idle: float) -> str:
        parts: dict[int, str] = {}
        total = None
        acknowledged = False
        deadline, quiet = time.time() + wait, time.time() + idle
        while time.time() < deadline:
            if time.time() > quiet:
                if acknowledged and not parts:
                    state = "request acknowledged but no response completed"
                else:
                    state = "no response" if not parts else f"response stalled after {len(parts)}/{total or '?'} chunks"
                raise AgentRequestTimeout(
                    f"{state} for serial request {seq} within {idle}s",
                    acknowledged=acknowledged,
                )
            try:
                line = waiter.get(timeout=0.2)
            except queue.Empty:
                continue
            fields = line.split("|")
            if fields[0] == "ACK":
                # A good request reached the single-threaded guest. Do not
                # retry while it is executing: the complete request deadline,
                # rather than the pre-ACK idle window, now governs the wait.
                acknowledged = True
                quiet = deadline
                continue
            if fields[0] == "ERR":
                message = base64.b64decode(fields[2]).decode("utf-8", "replace")
                if message.lower().startswith("crc mismatch on "):
                    raise RequestCrcError(message)
                raise RuntimeError(message)
            index, total, payload, checksum = int(fields[2]), int(fields[3]), fields[4], fields[5]
            if _crc32(payload) != checksum:
                raise IOError(f"serial response chunk {index}/{total} failed CRC")
            parts[index] = payload
            quiet = time.time() + idle
            if len(parts) == total:
                joined = "".join(parts[index] for index in sorted(parts))
                return base64.b64decode(joined).decode("utf-8", "replace") if joined else ""
        raise AgentRequestTimeout(
            f"incomplete serial response {seq}", acknowledged=acknowledged
        )

    def _write_wire_frame(self, frame: bytes) -> None:
        with self._write_lock:
            port = self._require_port()
            try:
                for offset in range(0, len(frame), 96):
                    chunk = frame[offset:offset + 96]
                    written = port.write(chunk)
                    if written != len(chunk):
                        raise IOError(
                            "short Windows vUART write: "
                            f"{written}/{len(chunk)} bytes"
                        )
                    port.flush()
                    if len(frame) > 96:
                        time.sleep(0.012)
            except Exception:
                self._close_port()
                raise

    def _await_put_chunk(
        self, waiter: queue.Queue[str], seq: int, index: int, total: int,
        *, final: bool, timeout: float = 30,
    ) -> str:
        deadline = time.monotonic() + timeout
        acknowledged = False
        while time.monotonic() < deadline:
            try:
                line = waiter.get(timeout=min(0.2, deadline - time.monotonic()))
            except queue.Empty:
                continue
            fields = line.split("|")
            if fields[0] == "ACK":
                acknowledged = True
                continue
            if fields[0] == "ERR":
                message = base64.b64decode(fields[2]).decode("utf-8", "replace")
                if message.lower().startswith("crc mismatch on "):
                    raise RequestCrcError(message)
                raise RuntimeError(message)
            response_index, response_total = int(fields[2]), int(fields[3])
            payload, checksum = fields[4], fields[5]
            if _crc32(payload) != checksum:
                raise IOError(
                    f"serial PUT response {response_index}/{response_total} failed CRC"
                )
            if final:
                if payload:
                    return base64.b64decode(payload).decode("utf-8", "replace")
            elif (
                response_index == index and response_total == total
                and payload == ""
            ):
                return ""
        raise AgentRequestTimeout(
            f"serial PUT chunk {index}/{total} did not complete",
            acknowledged=acknowledged,
        )

    def _native_put(
        self, raw: bytes, remote: str, *, fragment_size=300,
        idempotent=False,
    ) -> str:
        """Transfer bytes through the agent's in-process PUT state machine."""
        encoded = base64.b64encode(raw).decode("ascii")
        fragments = [
            encoded[offset:offset + fragment_size]
            for offset in range(0, len(encoded), fragment_size)
        ] or [""]
        payloads = [remote, *fragments]
        total = len(payloads)
        if not self._request_lock.acquire(timeout=1):
            raise BusyError("another guest request is active")
        waiter: queue.Queue[str] = queue.Queue()
        with self._write_lock:
            self._seq += 1
            seq = self._seq
        with self._active_request_lock:
            self._active_request = (seq, "PUT", time.monotonic())
        with self._waiters_lock:
            self._waiters[seq] = waiter
        try:
            for index, payload in enumerate(payloads, 1):
                wire_payload = _b64(payload)
                frame = (
                    f"REQ|{seq}|PUT|{index}|{total}|{wire_payload}|"
                    f"{_crc32(wire_payload)}\r\n"
                ).encode("ascii")
                for attempt in range(8):
                    self._write_wire_frame(frame)
                    try:
                        result = self._await_put_chunk(
                            waiter, seq, index, total, final=index == total,
                        )
                        break
                    except RequestCrcError:
                        continue
                    except AgentRequestTimeout:
                        if idempotent:
                            continue
                        raise
                else:
                    raise IOError(
                        f"serial PUT chunk {index}/{total} exhausted retries"
                    )
            return result
        finally:
            with self._waiters_lock:
                self._waiters.pop(seq, None)
            with self._active_request_lock:
                self._active_request = None
            self._request_lock.release()

    @staticmethod
    def _ps_quote(value: str) -> str:
        return "'" + value.replace("'", "''") + "'"

    def push(self, local: Path, remote: str, *, fragment_size=300) -> dict:
        local = local.expanduser().resolve(strict=True)
        if not local.is_file():
            raise ValueError(f"not a regular file: {local}")
        if not PureWindowsPath(remote).is_absolute():
            raise ValueError("remote path must be an absolute Windows path")
        raw = local.read_bytes()
        started = time.time()
        info = self.call("INFO", wait=5, idle=3, attempts=1)
        if "PUT=2" in info.split():
            reply = self._native_put(
                raw, remote, fragment_size=fragment_size, idempotent=True,
            )
        else:
            reply = self._multipart_put(raw, remote)
        if not reply.startswith("WROTE "):
            raise IOError(f"guest PUT did not confirm the file: {reply!r}")
        remote_q = self._ps_quote(remote)
        got = self.call(
            "PS", f"(Get-FileHash {remote_q} -Algorithm SHA256).Hash",
            wait=60, idle=30, attempts=1,
        ).strip().lower()
        want = hashlib.sha256(raw).hexdigest()
        if not got.endswith(want[-32:]):
            raise IOError(f"remote hash mismatch: expected {want}, got {got}")
        elapsed = time.time() - started
        return {"local": str(local), "remote": remote, "bytes": len(raw), "sha256": want, "seconds": elapsed}

    def _multipart_put(self, raw: bytes, remote: str, *, part_size=120) -> str:
        """Overwrite-safe fallback for pre-PUT=2 bounded agents."""
        parts_dir = remote + ".abg-parts"
        parts = [raw[offset:offset + part_size] for offset in range(0, len(raw), part_size)] or [b""]
        self.call(
            "PS",
            f"$d={self._ps_quote(parts_dir)};rm $d -Recurse -Force -ea 0;md $d -Force|Out-Null",
            wait=60, idle=30, attempts=4,
        )
        for index, part in enumerate(parts):
            path = str(PureWindowsPath(parts_dir) / f"{index:05d}.bin")
            for attempt in range(8):
                try:
                    self._native_put(part, path, fragment_size=120)
                    break
                except (RequestCrcError, AgentRequestTimeout, RuntimeError):
                    if attempt == 7:
                        raise
            else:  # pragma: no cover - loop either breaks or raises
                raise IOError(f"serial multipart PUT failed at part {index}")
        command = f'copy /b "{parts_dir}\\*.bin" "{remote}" /y >nul'
        output = self.call("RUN", command, wait=90, idle=30, attempts=4)
        match = re.search(r"(?m)^EXIT=(-?\d+)\s*$", output)
        if match is None or int(match.group(1)) != 0:
            raise IOError(f"guest multipart join failed: {output.strip()!r}")
        return f"WROTE {remote} {len(raw)} bytes"

    def pull(self, remote: str, local: Path) -> dict:
        encoded = self.call("GET", remote, wait=300, idle=300)
        raw = base64.b64decode(encoded)
        local = local.expanduser().resolve()
        local.parent.mkdir(parents=True, exist_ok=True)
        # Exclusive creation avoids silently overwriting operator evidence.
        with local.open("xb") as handle:
            handle.write(raw)
        return {"remote": remote, "local": str(local), "bytes": len(raw), "sha256": hashlib.sha256(raw).hexdigest()}

    def kd_start(self, host="127.0.0.1", port=50000) -> dict:
        if host not in ("127.0.0.1", "::1", "localhost"):
            raise ValueError("KD bridge must bind loopback")
        self._require_port()
        self.mode = "kd"
        self._kd = KdBridge(self, host, port)
        try:
            self._kd.start()
        except Exception:
            self._kd = None
            self.mode = "agent"
            raise
        return self.kd_status()

    def kd_stop(self) -> dict:
        if self._kd:
            self._kd.stop()
        self._kd = None
        self.mode = "agent"
        return self.kd_status()

    def kd_status(self) -> dict:
        return {
            "mode": self.mode,
            "listen": self._kd.address if self._kd else None,
            "client": bool(self._kd and self._kd.client),
            "capture": str(self._kd.capture_path) if self._kd else None,
        }

    def status(self) -> dict:
        owners = external_vuart_owners()
        return {
            "state": "connected" if self.port is not None else ("external-owner" if owners else "disconnected"),
            "agent_state": (
                "ready" if self.agent_ready
                else ("disabled" if not self.config.serial_agent_enabled else "waiting")
            ),
            "mode": self.mode,
            "device": self.config.vuart_device,
            "device_present": Path(self.config.vuart_device).exists(),
            "external_owners": [p.pid for p in owners],
            "connected_at": self.connected_at,
            "agent_ready_at": self.agent_ready[0] if self.agent_ready else None,
            "agent_banner": self.agent_ready[1] if self.agent_ready else None,
            "winpe_recovery_ready_at": (
                self.winpe_ready[0] if self.winpe_ready else None
            ),
            "winpe_recovery_banner": (
                self.winpe_ready[1] if self.winpe_ready else None
            ),
            "clock_sync_at": self.clock_sync[0] if self.clock_sync else None,
            "guest_clock": self.clock_sync[1] if self.clock_sync else None,
            "clock_sync_error": self.clock_sync_error,
            "active_request": self._active_request_status(),
            "blocked_request": self._blocked_request_status(),
            "recovery_active": self._recovery_active_status(),
            "console_log": str(self.console_path),
            "last_error": self.last_error,
            "kd": self.kd_status(),
        }

    def _active_request_status(self) -> dict | None:
        with self._active_request_lock:
            active = self._active_request
        if active is None:
            return None
        seq, verb, started = active
        return {
            "sequence": seq,
            "verb": verb,
            "seconds": time.monotonic() - started,
        }

    def _blocked_request_status(self) -> dict | None:
        with self._active_request_lock:
            blocked = self._blocked_request
        if blocked is None:
            return None
        seq, verb, started = blocked
        return {
            "sequence": seq,
            "verb": verb,
            "seconds": time.monotonic() - started,
            "recovery": "waiting-for-completion",
        }

    def _recovery_active_status(self) -> bool:
        with self._recovery_lock:
            return self._recovery_active


class KdBridge:
    """Transparent loopback TCP bridge for a serial Windows KD transport."""
    def __init__(self, manager: SerialAgentManager, host: str, port: int):
        self.manager = manager
        self.address = f"{host}:{port}"
        self.host, self.port = host, port
        self.client: socket.socket | None = None
        self._stop = threading.Event()
        self._ready = threading.Event()
        self._error: Exception | None = None
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.capture_path = manager.config.state_dir / "logs" / f"windows-kd-{stamp}.bin"
        self._capture = None
        self._capture_lock = threading.Lock()

    def start(self):
        self.capture_path.parent.mkdir(parents=True, exist_ok=True)
        self._capture = self.capture_path.open("xb", buffering=0)
        threading.Thread(target=self._serve, name="kd-bridge", daemon=True).start()
        if not self._ready.wait(2):
            self.stop()
            raise TimeoutError("KD bridge did not start")
        if self._error:
            error = self._error
            self.stop()
            raise error

    def stop(self):
        self._stop.set()
        if self.client:
            try:
                self.client.close()
            except Exception:
                pass
        with self._capture_lock:
            if self._capture:
                self._capture.close()
                self._capture = None

    def _serve(self):
        try:
            server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            server.bind((self.host, self.port))
            server.listen(1)
            server.settimeout(0.5)
            self._ready.set()
            while not self._stop.is_set():
                try:
                    client, _ = server.accept()
                except TimeoutError:
                    continue
                self.client = client
                try:
                    while not self._stop.is_set():
                        data = client.recv(65536)
                        if not data:
                            break
                        with self.manager._write_lock:
                            port = self.manager.port
                            if port is None:
                                raise NotConnectedError("Windows vUART disconnected during KD session")
                            port.write(data)
                            port.flush()
                finally:
                    client.close()
                    self.client = None
        except Exception as exc:
            self._error = exc
            self._ready.set()
        finally:
            if "server" in locals():
                server.close()

    def from_target(self, data: bytes):
        with self._capture_lock:
            if self._capture:
                self._capture.write(data)
        if self.client:
            try:
                self.client.sendall(data)
            except OSError:
                pass
