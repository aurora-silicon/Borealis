# Copyright (c) 2026 Aurora Silicon

class AuroraDbgError(RuntimeError):
    """Base error with a stable CLI-facing message."""


class RpcError(AuroraDbgError):
    def __init__(self, code: str, message: str, data=None):
        super().__init__(message)
        self.code = code
        self.data = data


class BusyError(AuroraDbgError):
    """A hardware endpoint is owned by another process or operation."""


class NotConnectedError(AuroraDbgError):
    """The requested managed transport is not connected."""


class DaemonReloadRequired(AuroraDbgError):
    """The idle daemon exited because its loaded source is stale."""


class ReloadRefused(AuroraDbgError):
    """Updated source failed to import, so the loaded daemon kept running.

    Distinct from :class:`DaemonReloadRequired`: that one means "retry, the
    successor has the new code", and the client retries it automatically.  This
    one means "there is no usable successor" and must never be retried -- the
    daemon still owns the target and any paused guest, and the caller has to
    fix the source instead.
    """
