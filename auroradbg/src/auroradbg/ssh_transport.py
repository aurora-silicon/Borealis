# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import base64
import hashlib
import os
import re
import subprocess
import time
import uuid
from pathlib import Path, PureWindowsPath


class SshUnavailable(RuntimeError):
    """The guest could not be reached over SSH.

    This is always recoverable by falling back to the serial agent, which is
    the only channel that exists before the guest has networking.
    """


# cmd.exe caps a command line at 8191 characters and -EncodedCommand spends
# 2.67 of them per script character (UTF-16LE, then base64). Anything larger
# is staged as a file rather than inlined, so script size is never a limit.
_MAX_INLINE_ENCODED = 6000

# PowerShell serialises progress/error records to stderr as a CLIXML preamble
# when its host is not a console. That is transport noise, not guest output.
_CLIXML = re.compile(r"#< CLIXML\s*(?:<Objs\b.*?</Objs>)?\s*", re.DOTALL)

# Prepended to every script: the "Preparing modules for first use" progress
# records are what produce the CLIXML noise in the first place.
_PREAMBLE = "$ProgressPreference='SilentlyContinue';"


def _encode_command(script: str) -> str:
    return base64.b64encode(script.encode("utf-16-le")).decode("ascii")


def _ps_quote(value: str) -> str:
    return "'" + value.replace("'", "''") + "'"


def _scp_path(remote: str) -> str:
    """Render a Windows path for scp's SFTP backend.

    OpenSSH 9+ uses SFTP for scp, so the remote path is *not* expanded by a
    shell: it is sent verbatim and needs no quoting. Forward slashes are
    accepted by the Windows SFTP server and avoid any backslash ambiguity.
    """
    return remote.replace("\\", "/")


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


# Mirrors Invoke-BoundedCmd/Invoke-BoundedProcess in the serial agent exactly:
# a temporary batch file (so pipes, redirection and nested quotes survive
# without reconstructing cmd.exe's quoting rules), the same '""path""' argument
# form, and asynchronous stdout/stderr reads so a full pipe buffer cannot
# deadlock the child. The reply keeps the agent's "EXIT=<code>\n<output>"
# shape, which windows.shutdown and the CLI both parse.
_RUN_TEMPLATE = """\
$ProgressPreference='SilentlyContinue'
$c=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('{payload}'))
$b=Join-Path $env:TEMP ('abg-'+[Guid]::NewGuid().ToString('N')+'.cmd')
[IO.File]::WriteAllText($b,"@echo off`r`n$c`r`nexit /b %errorlevel%`r`n",[Text.Encoding]::Default)
try {{
    $si=[Diagnostics.ProcessStartInfo]::new()
    $si.FileName=$env:ComSpec
    $si.Arguments='/d /s /c ""'+$b+'""'
    $si.UseShellExecute=$false
    $si.CreateNoWindow=$true
    $si.RedirectStandardOutput=$true
    $si.RedirectStandardError=$true
    $p=[Diagnostics.Process]::new()
    $p.StartInfo=$si
    [void]$p.Start()
    $so=$p.StandardOutput.ReadToEndAsync()
    $se=$p.StandardError.ReadToEndAsync()
    $p.WaitForExit()
    "EXIT=$($p.ExitCode)"
    [Console]::Out.Write($so.GetAwaiter().GetResult()+$se.GetAwaiter().GetResult())
}} finally {{
    Remove-Item -LiteralPath $b -Force -ErrorAction SilentlyContinue
}}
"""


class SshTransport:
    """Guest command execution and file transfer over SSH.

    This exists because the vUART is a virtual device: every access the guest
    serial driver makes traps to m1n1's hypervisor, so the serial agent is
    both slow and expensive. SSH costs approximately nothing and has no
    framing, chunking or CRC layer to go wrong.

    It deliberately does NOT replace the serial agent. SSH does not exist
    until the guest has finished bringing up networking, so the serial banner
    remains the authority for boot completion.
    """

    def __init__(
        self,
        host: str,
        *,
        connect_timeout: int = 5,
        probe_ttl: float = 10.0,
        enabled: bool = True,
        ssh: str = "ssh",
        scp: str = "scp",
        runner=subprocess.run,
    ):
        self.host = host
        self.connect_timeout = connect_timeout
        self.probe_ttl = probe_ttl
        self.enabled = enabled and bool(host)
        self.ssh = ssh
        self.scp = scp
        self._runner = runner
        self._probe: tuple[float, bool] | None = None

    # ---- plumbing -------------------------------------------------------
    def _options(self) -> list[str]:
        # BatchMode keeps a missing/locked key from hanging on a prompt. Note
        # that a BatchMode failure means "no usable key in the agent", not
        # "the guest is misconfigured".
        return [
            "-o", "BatchMode=yes",
            "-o", f"ConnectTimeout={self.connect_timeout}",
        ]

    def _exec(self, args: list[str], *, timeout: float):
        try:
            return self._runner(
                args, capture_output=True, text=True, timeout=timeout, check=False,
            )
        except subprocess.TimeoutExpired as exc:
            raise SshUnavailable(
                f"ssh to {self.host} exceeded {timeout}s"
            ) from exc
        except FileNotFoundError as exc:
            raise SshUnavailable(f"{args[0]} is not installed on this host") from exc

    def _text(self, completed) -> str:
        # 255 is OpenSSH's own failure code. A guest command that genuinely
        # exits 255 is reported through the EXIT= line, not through this.
        if completed.returncode == 255:
            raise SshUnavailable(
                f"ssh to {self.host} failed: {completed.stderr.strip()!r}"
            )
        merged = (completed.stdout or "") + (completed.stderr or "")
        return _CLIXML.sub("", merged)

    def available(self, *, force: bool = False) -> bool:
        """Cheap cached reachability probe."""
        if not self.enabled:
            return False
        now = time.monotonic()
        if not force and self._probe and now - self._probe[0] < self.probe_ttl:
            return self._probe[1]
        try:
            completed = self._exec(
                [self.ssh, *self._options(), self.host, "exit"],
                timeout=self.connect_timeout + 5,
            )
            ok = completed.returncode == 0
        except SshUnavailable:
            ok = False
        self._probe = (now, ok)
        return ok

    def invalidate(self) -> None:
        self._probe = None

    # ---- execution ------------------------------------------------------
    def powershell(self, script: str, *, timeout: float = 120) -> str:
        body = _PREAMBLE + script
        encoded = _encode_command(body)
        if len(encoded) <= _MAX_INLINE_ENCODED:
            args = [
                self.ssh, *self._options(), self.host,
                "powershell", "-NoProfile", "-NonInteractive",
                "-ExecutionPolicy", "Bypass", "-EncodedCommand", encoded,
            ]
            return self._text(self._exec(args, timeout=timeout))
        return self._staged_powershell(body, timeout=timeout)

    def _staged_powershell(self, body: str, *, timeout: float) -> str:
        """Run a script too large for cmd.exe's command line."""
        remote = f"C:/Windows/Temp/abg-{uuid.uuid4().hex}.ps1"
        local = Path(os.environ.get("TMPDIR", "/tmp")) / f"abg-{uuid.uuid4().hex}.ps1"
        # A BOM keeps Windows PowerShell from decoding UTF-8 as the ANSI
        # code page when it reads the file.
        local.write_bytes(b"\xef\xbb\xbf" + body.encode("utf-8"))
        try:
            self._scp(str(local), f"{self.host}:{remote}", timeout=timeout)
            args = [
                self.ssh, *self._options(), self.host,
                "powershell", "-NoProfile", "-NonInteractive",
                "-ExecutionPolicy", "Bypass", "-File", remote.replace("/", "\\"),
            ]
            return self._text(self._exec(args, timeout=timeout))
        finally:
            local.unlink(missing_ok=True)
            try:
                self._exec(
                    [
                        self.ssh, *self._options(), self.host,
                        "powershell", "-NoProfile", "-NonInteractive",
                        "-EncodedCommand",
                        _encode_command(
                            f"Remove-Item -LiteralPath {_ps_quote(remote)} "
                            "-Force -ErrorAction SilentlyContinue"
                        ),
                    ],
                    timeout=30,
                )
            except SshUnavailable:
                pass

    def run(self, command: str, *, timeout: float = 120) -> str:
        payload = base64.b64encode(command.encode("utf-8")).decode("ascii")
        return self.powershell(
            _RUN_TEMPLATE.format(payload=payload), timeout=timeout,
        )

    # ---- transfer -------------------------------------------------------
    def _scp(self, source: str, destination: str, *, timeout: float) -> None:
        completed = self._exec(
            [self.scp, "-q", *self._options(), source, destination],
            timeout=timeout,
        )
        if completed.returncode == 255:
            # OpenSSH's own failure code: the link went away. This is the
            # recoverable case, and callers fall back to serial on it. A
            # genuine transfer or verification failure must NOT come out as
            # SshUnavailable, or corruption would be silently retried
            # somewhere else instead of being reported.
            raise SshUnavailable(
                f"scp to {self.host} failed: {completed.stderr.strip()!r}"
            )
        if completed.returncode != 0:
            raise IOError(
                f"scp {source} -> {destination} failed "
                f"({completed.returncode}): {completed.stderr.strip()!r}"
            )

    def _remote_size_and_hash(self, remote: str) -> tuple[int, str]:
        reply = self.powershell(
            f"$f=Get-Item -LiteralPath {_ps_quote(remote)} -ErrorAction Stop;"
            f"$h=(Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash;"
            "'ABGSTAT {0} {1}' -f $f.Length,$h",
            timeout=300,
        )
        match = re.search(r"ABGSTAT\s+(\d+)\s+([0-9a-fA-F]{64})", reply)
        if match is None:
            raise IOError(f"guest did not report {remote}: {reply.strip()!r}")
        return int(match.group(1)), match.group(2).lower()

    def push(self, local: Path, remote: str, *, timeout: float = 1800) -> dict:
        if not PureWindowsPath(remote).is_absolute():
            raise ValueError("remote path must be an absolute Windows path")
        raw_size = local.stat().st_size
        want = _sha256_file(local)
        started = time.monotonic()
        self.powershell(
            f"$d=Split-Path -Parent {_ps_quote(remote)};"
            "if($d -and -not (Test-Path -LiteralPath $d)){"
            "New-Item -ItemType Directory -Path $d -Force|Out-Null}",
            timeout=60,
        )
        self._scp(str(local), f"{self.host}:{_scp_path(remote)}", timeout=timeout)
        got_size, got_hash = self._remote_size_and_hash(remote)
        if got_size != raw_size or got_hash != want:
            raise IOError(
                f"guest verification mismatch for {remote}: "
                f"expected {raw_size}/{want}, got {got_size}/{got_hash}"
            )
        return {
            "local": str(local), "remote": remote, "bytes": raw_size,
            "sha256": want, "seconds": time.monotonic() - started,
        }

    def pull(self, remote: str, local: Path, *, timeout: float = 1800) -> dict:
        want_size, want_hash = self._remote_size_and_hash(remote)
        local.parent.mkdir(parents=True, exist_ok=True)
        staging = local.with_name(local.name + f".abg-{uuid.uuid4().hex}.part")
        try:
            self._scp(
                f"{self.host}:{_scp_path(remote)}", str(staging), timeout=timeout,
            )
            got_size = staging.stat().st_size
            got_hash = _sha256_file(staging)
            if got_size != want_size or got_hash != want_hash:
                raise IOError(
                    f"transfer mismatch for {remote}: expected "
                    f"{want_size}/{want_hash}, got {got_size}/{got_hash}"
                )
            # Exclusive creation, matching the serial path: never silently
            # overwrite operator evidence.
            handle = os.open(local, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            try:
                with open(handle, "wb", closefd=True) as sink, staging.open("rb") as src:
                    for block in iter(lambda: src.read(1024 * 1024), b""):
                        sink.write(block)
            except BaseException:
                local.unlink(missing_ok=True)
                raise
        finally:
            staging.unlink(missing_ok=True)
        return {
            "remote": remote, "local": str(local), "bytes": want_size,
            "sha256": want_hash,
        }
