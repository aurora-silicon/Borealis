# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import argparse
import errno
import fcntl
import os
import signal
import socket
import threading
import time
import traceback

from .config import Config
from .protocol import encode_frame, read_frame
from .service import AuroraService


class Daemon:
    def __init__(self, config: Config):
        self.config = config
        self.service = AuroraService(config)
        self.stop_event = threading.Event()
        self.server: socket.socket | None = None
        self._singleton_lock = None
        self._handlers: set[threading.Thread] = set()
        self._handlers_lock = threading.Lock()

    def _acquire_singleton(self, timeout=40.0) -> bool:
        """Own a process lock that cannot be invalidated by socket unlink.

        A retiring daemon used to unlink its pathname before releasing USB
        ownership. An autostart race could bind one listener, have that path
        unlinked by the retiree, then bind a second listener to the same name.
        Both processes would subsequently drain the same physical UART. The
        flock survives pathname churn and is held for the daemon lifetime.
        """
        self.config.state_dir.mkdir(parents=True, exist_ok=True)
        lock_path = self.config.state_dir / "daemon.lock"
        lock = lock_path.open("a+")
        deadline = time.monotonic() + timeout
        while True:
            try:
                fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                lock.seek(0)
                lock.truncate()
                lock.write(f"{os.getpid()}\n")
                lock.flush()
                self._singleton_lock = lock
                return True
            except BlockingIOError:
                # If the owner is fully available, the requested end state
                # already exists. If it is retiring, wait to inherit the lock
                # instead of spawning an unbounded family of losing daemons.
                try:
                    probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    probe.settimeout(0.2)
                    probe.connect(str(self.config.socket))
                except OSError:
                    probe.close()
                else:
                    probe.close()
                    lock.close()
                    return False
                if time.monotonic() >= deadline:
                    lock.close()
                    return False
                time.sleep(0.05)

    def _release_singleton(self) -> None:
        if self._singleton_lock is None:
            return
        fcntl.flock(self._singleton_lock.fileno(), fcntl.LOCK_UN)
        self._singleton_lock.close()
        self._singleton_lock = None

    def run(self) -> int:
        self.config.socket.parent.mkdir(parents=True, exist_ok=True)
        if not self._acquire_singleton():
            return 0
        if self.config.socket.exists():
            try:
                probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                probe.settimeout(0.2)
                probe.connect(str(self.config.socket))
            except OSError:
                self.config.socket.unlink()
            else:
                probe.close()
                # Autostart requests may race while an existing daemon is
                # coming up. The requested end state already exists.
                self._release_singleton()
                return 0
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self.server.bind(str(self.config.socket))
        except OSError as exc:
            self.server.close()
            self.server = None
            # bind(2) is the atomic singleton boundary. Another racing daemon
            # won after our probe, so leave its socket alone and exit quietly.
            if exc.errno in (errno.EADDRINUSE, errno.EEXIST):
                self._release_singleton()
                return 0
            self._release_singleton()
            raise
        os.chmod(self.config.socket, 0o600)
        self.server.listen(32)
        self.server.settimeout(0.5)
        self.service.start()
        try:
            while not self.stop_event.is_set() and not self.service.shutdown_requested:
                try:
                    conn, _ = self.server.accept()
                except TimeoutError:
                    continue
                self._start_handler(conn)
        finally:
            self.server.close()
            # Stop admitting new RPCs and expose the retirement boundary to
            # reconnecting clients immediately. The process flock—not this
            # pathname—prevents a successor from binding or touching USB
            # until all handlers and hardware owners below are drained.
            self.config.socket.unlink(missing_ok=True)
            # Event-follow and build-progress calls may otherwise retain a
            # handler until their long-poll deadline. Wake them before the
            # handler drain; they return an empty, valid batch.
            close_events = getattr(getattr(self.service, "events", None), "close", None)
            if callable(close_events):
                close_events()
            # A reload request sets shutdown_requested inside its RPC handler.
            # Do not let the process retire (and kill a daemon thread) before
            # that handler has delivered DaemonReloadRequired to the client.
            self._drain_handlers()
            try:
                self.service.stop()
            finally:
                self._release_singleton()
        return 0

    def _start_handler(self, conn: socket.socket) -> None:
        # RPC handlers must not make a source reload unkillable.  A wedged HV
        # evaluation used to keep one non-daemon handler alive forever after
        # the control socket was removed, leaving every new `abg` invocation
        # waiting for a daemon that could never start.
        thread = threading.Thread(
            target=self._handle_tracked, args=(conn,), daemon=True
        )
        with self._handlers_lock:
            self._handlers.add(thread)
        thread.start()

    def _handle_tracked(self, conn: socket.socket) -> None:
        try:
            self._handle(conn)
        finally:
            with self._handlers_lock:
                self._handlers.discard(threading.current_thread())

    def _drain_handlers(self, timeout: float = 5.0) -> None:
        deadline = time.monotonic() + timeout
        while True:
            with self._handlers_lock:
                handlers = list(self._handlers)
            if not handlers:
                return
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return
            for thread in handlers:
                thread.join(timeout=min(0.1, remaining))

    def _handle(self, conn: socket.socket):
        with conn:
            request_id = None
            try:
                request = read_frame(conn.makefile("rb", buffering=0))
                request_id = request.get("id")
                result = self.service.dispatch(request["method"], request.get("params") or {})
                response = {"jsonrpc": "2.0", "id": request_id, "result": result}
            except Exception as exc:
                response = {
                    "jsonrpc": "2.0", "id": request_id,
                    "error": {
                        "code": type(exc).__name__, "message": str(exc),
                        "data": {"traceback": traceback.format_exc()},
                    },
                }
            try:
                conn.sendall(encode_frame(response))
            except (BrokenPipeError, ConnectionResetError):
                # A timed-out/interrupted CLI may close while a long RPC is
                # finishing. The work and its events remain valid.
                return


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(prog="auroradbg-daemon")
    parser.add_argument("--config")
    args = parser.parse_args(argv)
    config = Config.load(None if args.config is None else __import__("pathlib").Path(args.config))
    daemon = Daemon(config)

    def stop(_signum, _frame):
        daemon.stop_event.set()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    return daemon.run()


if __name__ == "__main__":
    raise SystemExit(main())
