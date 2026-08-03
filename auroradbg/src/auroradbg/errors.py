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
