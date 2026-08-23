# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import contextlib
import io
import os
import sys
import threading
import time
import traceback
from pathlib import Path
from typing import Any

from .config import Config
from .errors import BusyError, NotConnectedError
from .introspection import invoke, method_catalog
from .processes import external_proxy_owners
from .values import jsonable


class M1N1Manager:
    """Own the direct proxy connection whenever no hypervisor client owns it."""

    def __init__(self, config: Config, *, events=None):
        self.config = config
        self.events = events
        self.iface = None
        self.proxy = None
        self.utils = None
        self.last_error: str | None = None
        self.connected_at: float | None = None
        self._lock = threading.RLock()
        self._stop = threading.Event()
        self._suspended = threading.Event()
        self._connected = threading.Event()
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        if not self.config.auto_connect or self._thread is not None:
            return
        self._thread = threading.Thread(target=self._reconnect_loop, name="m1n1-reconnect", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self.disconnect()
        if self._thread:
            self._thread.join(timeout=2)

    def _reconnect_loop(self) -> None:
        while not self._stop.wait(self.config.proxy_poll_seconds):
            if self._suspended.is_set():
                continue
            if self.proxy is not None:
                continue
            self.config.refresh_unresolved_serial_pair()
            if not Path(self.config.proxy_device).exists() or external_proxy_owners():
                continue
            try:
                self.connect()
            except Exception as exc:
                self.last_error = f"{type(exc).__name__}: {exc}"

    def suspend(self) -> None:
        """Release the direct proxy and keep auto-connect out of a boot handoff."""
        self._suspended.set()
        self.disconnect()

    def resume(self) -> None:
        """Allow the background owner to reclaim the proxy after a launcher exits."""
        self._suspended.clear()

    def _load_api(self):
        proxyclient = self.config.m1n1 / "proxyclient"
        if not proxyclient.exists():
            raise FileNotFoundError(f"m1n1 proxyclient not found: {proxyclient}")
        if str(proxyclient) not in sys.path:
            sys.path.insert(0, str(proxyclient))
        from m1n1.proxy import M1N1Proxy, UartInterface
        from m1n1.proxyutils import ProxyUtils, bootstrap_port
        return UartInterface, M1N1Proxy, bootstrap_port, ProxyUtils

    def connect(self) -> dict:
        with self._lock:
            if self.proxy is not None:
                return self.status()
            owners = external_proxy_owners()
            if owners:
                raise BusyError(f"proxy is owned by pid(s) {', '.join(str(p.pid) for p in owners)}")
            UartInterface, M1N1Proxy, bootstrap_port, ProxyUtils = self._load_api()
            os.environ["M1N1DEVICE"] = self.config.proxy_device
            iface = UartInterface(self.config.proxy_device)
            try:
                proxy = M1N1Proxy(iface, debug=False)
                bootstrap_port(iface, proxy)
                utils = ProxyUtils(proxy)
            except Exception:
                iface.dev.close()
                raise
            self.iface, self.proxy, self.utils = iface, proxy, utils
            self.connected_at = time.time()
            self._connected.set()
            self.last_error = None
            if self.events:
                self.events.publish("m1n1.connected", {"device": self.config.proxy_device})
            return self.status()

    def disconnect(self) -> None:
        with self._lock:
            iface_was_connected = self.iface is not None
            if self.iface is not None:
                try:
                    self.iface.dev.close()
                except Exception:
                    pass
            self.iface = self.proxy = self.utils = None
            self.connected_at = None
            self._connected.clear()
            if self.events and iface_was_connected:
                self.events.publish("m1n1.disconnected", {"device": self.config.proxy_device})

    def scopes(self) -> dict[str, Any]:
        if self.proxy is None:
            raise NotConnectedError("m1n1 direct proxy is not connected")
        return {"iface": self.iface, "p": self.proxy, "u": self.utils}

    def wait_connected(self, timeout: float = 60) -> dict:
        if not self._connected.wait(timeout):
            raise TimeoutError(f"m1n1 did not reconnect within {timeout}s")
        return self.status()

    def probe(self) -> dict:
        """Require one live framed NOP from the cached resident proxy.

        ``status() == connected`` only proves that an earlier bootstrap
        succeeded.  A target reset can invalidate that open handle before the
        reconnect thread observes a device-node change.  Boot recovery must
        not hand such a stale connection to a launcher.
        """
        with self._lock:
            if self.proxy is None or self.iface is None:
                raise NotConnectedError("m1n1 direct proxy is not connected")
            try:
                self.iface.nop()
            except Exception as exc:
                self.last_error = f"{type(exc).__name__}: {exc}"
                self.disconnect()
                raise RuntimeError(
                    f"resident m1n1 protocol probe failed: {self.last_error}"
                ) from None
            return self.status()

    def methods(self) -> dict:
        with self._lock:
            if self.proxy is not None:
                return method_catalog(self.scopes())
            UartInterface, M1N1Proxy, _, ProxyUtils = self._load_api()
            return method_catalog({"iface": UartInterface, "p": M1N1Proxy, "u": ProxyUtils})

    def call(self, scope: str, method: str, args: list, kwargs: dict) -> dict:
        with self._lock:
            output = io.StringIO()
            try:
                with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                    result = invoke(self.scopes(), scope, method, args, kwargs)
                return {"value": jsonable(result), "output": output.getvalue()}
            except Exception as exc:
                # Only transport failures poison the cached handle. A bad API
                # name or argument is a caller error and must not turn into a
                # needless USB reconnect cycle.
                error = traceback.format_exc()
                self.last_error = error.splitlines()[-1]
                if isinstance(exc, OSError) or any(
                    token in type(exc).__name__.lower()
                    for token in ("uart", "serial", "usb", "transport")
                ):
                    self.disconnect()
                raise RuntimeError(error) from None

    def evaluate(self, code: str) -> dict:
        with self._lock:
            scopes = self.scopes()
            output = io.StringIO()
            try:
                with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                    try:
                        compiled = compile(code, "<auroradbg>", "eval")
                    except SyntaxError:
                        compiled = compile(code, "<auroradbg>", "exec")
                        exec(compiled, scopes, scopes)
                        value = None
                    else:
                        value = eval(compiled, scopes, scopes)
            except Exception as exc:
                error = traceback.format_exc()
                self.last_error = error.splitlines()[-1]
                if isinstance(exc, OSError) or any(
                    token in type(exc).__name__.lower()
                    for token in ("uart", "serial", "usb", "transport")
                ):
                    self.disconnect()
                captured = output.getvalue()
                # eval redirects the proxy's interleaved TTY stream.  If the
                # target resets mid-request, returning only the host serial
                # exception loses the last and most useful target messages.
                # Mirror them into daemon.log and include them in the RPC
                # failure before invalidating the connection.
                if captured:
                    print(captured, end="")
                raise RuntimeError(captured + error) from None
            return {"value": jsonable(value), "output": output.getvalue()}

    def status(self) -> dict:
        owners = external_proxy_owners()
        return {
            "state": (
                "connected" if self.proxy is not None else
                "suspended" if self._suspended.is_set() else
                "external-owner" if owners else "disconnected"
            ),
            "device": self.config.proxy_device,
            "device_present": Path(self.config.proxy_device).exists(),
            "connected_at": self.connected_at,
            "external_owners": [p.pid for p in owners],
            "last_error": self.last_error,
        }
