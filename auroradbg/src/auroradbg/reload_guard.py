# Copyright (c) 2026 Aurora Silicon

"""Refuse to retire a working daemon for source that cannot even import.

ABG hot-reloads itself: any change to its own Python source makes the loaded
daemon retire so the next client call starts a successor on the new code.  That
is not a build step.  The daemon is the only process holding the target's
proxy/vUART pair, and when a guest is paused it is the only thing that can
resume or recover it.  So a broken shared file does not fail a build -- it
kills the controller and every in-flight client call.  That has already cost
~4 minutes with no hardware control, and came close to happening with a paused
guest and no controller left to resume it, which strands the guest.

The fix is to check before promoting: import the candidate module set in a
throwaway interpreter and let the loaded daemon retire only if every module
imports.  On refusal the daemon keeps running its loaded revision, hardware
ownership is never dropped, and the requested method fails with the offending
file and line instead of the socket disappearing.

**A syntax parse is not sufficient.**  One of the two real breakages was a
``TypeError`` raised while executing a perfectly parseable module body: the
file compiled and still killed the daemon.  Import is the weakest check that
actually executes module bodies, which is the property that matters.

Two files in this package are executed inside a foreign namespace rather than
imported (m1n1's ``run_guest`` globals, where ``hv`` and the proxyclient are
bound), so importing them is *defined* to fail.  They declare that themselves
by assigning a reason to :data:`EXEMPT_MARKER` at module scope.  The
declaration lives in the file it describes -- there is no list of exempt names
maintained anywhere else -- and the sweep reads it by parsing, never by
executing.  A file that needs an exemption and does not declare one fails the
sweep loudly rather than being silently skipped.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

PACKAGE = "auroradbg"

#: Module-scope assignment naming why a file in this package is not importable.
#: The value must be a non-empty string literal; anything else is ignored and
#: the module is imported normally.
EXEMPT_MARKER = "AURORADBG_NOT_IMPORTABLE"

#: The sweep is a bounded subprocess.  Importing this package takes well under
#: a second; the budget exists so a module that blocks at import cannot hang an
#: RPC handler.
PROBE_TIMEOUT = 60.0


# Run in a throwaway interpreter, so it must not import anything from this
# package.  It is embedded as source rather than shipped as a module file on
# purpose: the loaded daemon holds this text in memory, so a broken *candidate*
# copy of this very file is still reported by a working probe instead of
# disabling the check that would have caught it.
_PROBE_SOURCE = r'''
import ast
import importlib
import importlib.util
import json
import os
import pkgutil
import sys
import traceback

package, root, marker, report = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
sys.path.insert(0, root)
real_root = os.path.realpath(root)


def emit(payload):
    with open(report, "w", encoding="utf-8") as stream:
        json.dump(payload, stream)
    raise SystemExit(0)


def fail(module, exc, origin):
    if isinstance(exc, SyntaxError) and exc.filename:
        file, line = exc.filename, exc.lineno
    else:
        file, line = origin, None
        frame = exc.__traceback__
        while frame is not None:
            name = frame.tb_frame.f_code.co_filename
            if os.path.realpath(name).startswith(real_root):
                file, line = name, frame.tb_lineno
            frame = frame.tb_next
    emit({
        "ok": False,
        "module": module,
        "file": file or "",
        "line": line,
        "reason": "%s: %s" % (type(exc).__name__, exc),
        "traceback": traceback.format_exc()[-4000:],
    })


def exempt_reason(tree):
    for node in tree.body:
        if isinstance(node, ast.Assign):
            targets = node.targets
        elif isinstance(node, ast.AnnAssign):
            targets = [node.target]
        else:
            continue
        if not any(isinstance(t, ast.Name) and t.id == marker for t in targets):
            continue
        value = node.value
        if (
            isinstance(value, ast.Constant)
            and isinstance(value.value, str)
            and value.value.strip()
        ):
            return value.value
    return None


try:
    root_module = importlib.import_module(package)
except BaseException as exc:
    fail(package, exc, os.path.join(root, package, "__init__.py"))

# Prove the candidate tree is what got imported.  An editable install, a stale
# .pth, or a meta-path finder could otherwise resolve the package somewhere
# else entirely and the sweep would report on source nobody is about to load.
resolved = os.path.realpath(getattr(root_module, "__file__", "") or "")
if not resolved.startswith(real_root):
    emit({
        "ok": False,
        "module": package,
        "file": resolved,
        "line": None,
        "reason": (
            "ImportResolutionError: %s resolved to %s, outside the candidate "
            "tree %s; the sweep would have reported on source that is not the "
            "one about to be loaded" % (package, resolved or "<unknown>", real_root)
        ),
        "traceback": "",
    })

try:
    names = sorted(
        info.name
        for info in pkgutil.walk_packages(root_module.__path__, prefix=package + ".")
    )
except BaseException as exc:
    fail(package, exc, getattr(root_module, "__file__", "") or "")

imported = []
exempt = {}
for name in names:
    try:
        spec = importlib.util.find_spec(name)
    except BaseException as exc:
        fail(name, exc, "")
    origin = (getattr(spec, "origin", None) or "") if spec is not None else ""
    reason = None
    source = None
    if origin.endswith(".py"):
        try:
            with open(origin, "r", encoding="utf-8") as stream:
                source = stream.read()
            reason = exempt_reason(ast.parse(source, filename=origin))
        except BaseException as exc:
            fail(name, exc, origin)
    if reason is not None:
        # Not importable by construction, so the strongest available check is
        # that it still compiles.  Recorded as exempt, never as imported.
        try:
            compile(source, origin, "exec")
        except BaseException as exc:
            fail(name, exc, origin)
        exempt[name] = reason
        continue
    try:
        importlib.import_module(name)
    except BaseException as exc:
        fail(name, exc, origin)
    imported.append(name)

emit({"ok": True, "imported": imported, "exempt": exempt})
'''


@dataclass(frozen=True, slots=True)
class ImportFailure:
    module: str
    file: str
    line: int | None
    reason: str
    traceback: str = ""

    def as_dict(self) -> dict:
        return {
            "module": self.module,
            "file": self.file,
            "line": self.line,
            "reason": self.reason,
        }


@dataclass(frozen=True, slots=True)
class ImportSweep:
    imported: tuple[str, ...] = ()
    exempt: dict[str, str] = field(default_factory=dict)
    failure: ImportFailure | None = None

    @property
    def ok(self) -> bool:
        return self.failure is None

    @property
    def modules(self) -> tuple[str, ...]:
        return tuple(sorted((*self.imported, *self.exempt)))


def package_root(package: str = PACKAGE) -> Path:
    """Directory that must be on ``sys.path`` for ``package`` to import.

    Derived from this module's own location so the sweep always probes the
    tree whose content :func:`package_source_revision` hashed, not whichever
    copy an environment variable happens to point at.
    """
    if package != PACKAGE:
        raise ValueError(f"cannot derive a root for foreign package {package!r}")
    return Path(__file__).resolve().parent.parent


def sweep_package_imports(
    package: str = PACKAGE,
    root: Path | str | None = None,
    timeout: float = PROBE_TIMEOUT,
    executable: str | None = None,
) -> ImportSweep:
    """Import every discovered module of ``package`` in a throwaway interpreter.

    Discovery is :mod:`pkgutil` over the candidate tree, never a curated list,
    so a module added tomorrow is swept tomorrow without anyone remembering to
    register it.
    """
    root = Path(root) if root is not None else package_root(package)
    with tempfile.TemporaryDirectory(prefix="abg-import-sweep-") as scratch:
        report = Path(scratch) / "sweep.json"
        command = [
            executable or sys.executable,
            "-I",
            "-c",
            _PROBE_SOURCE,
            package,
            str(root),
            EXEMPT_MARKER,
            str(report),
        ]
        try:
            completed = subprocess.run(
                command,
                capture_output=True,
                text=True,
                timeout=timeout,
                cwd=scratch,
                env={
                    **{
                        key: value
                        for key, value in os.environ.items()
                        if key in ("PATH", "HOME", "TMPDIR", "LANG", "LC_ALL")
                    },
                    "PYTHONDONTWRITEBYTECODE": "1",
                },
            )
        except subprocess.TimeoutExpired:
            return ImportSweep(failure=ImportFailure(
                module=package, file=str(root), line=None,
                reason=(
                    f"TimeoutExpired: importing {package} did not finish within "
                    f"{timeout:g}s; a module blocks at import"
                ),
            ))
        except OSError as exc:
            return ImportSweep(failure=ImportFailure(
                module=package, file=str(root), line=None,
                reason=f"{type(exc).__name__}: could not run the import probe: {exc}",
            ))
        try:
            payload = json.loads(report.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            # The probe writes its verdict to a file precisely so module-level
            # printing cannot corrupt it.  No file means the probe itself died.
            return ImportSweep(failure=ImportFailure(
                module=package, file=str(root), line=None,
                reason=(
                    f"{type(exc).__name__}: the import probe produced no verdict "
                    f"(exit {completed.returncode}): "
                    f"{(completed.stderr or completed.stdout or '').strip()[-2000:]}"
                ),
            ))
    if payload.get("ok"):
        return ImportSweep(
            imported=tuple(payload.get("imported", ())),
            exempt=dict(payload.get("exempt", {})),
        )
    return ImportSweep(failure=ImportFailure(
        module=payload.get("module", package),
        file=payload.get("file", ""),
        line=payload.get("line"),
        reason=payload.get("reason", "unknown import failure"),
        traceback=payload.get("traceback", ""),
    ))


class ReloadGuard:
    """Gate between "the source changed" and "retire this daemon".

    The refusal record is scoped to the exact source revision it was produced
    for.  A refusal about revision A is never reported while the tree is at
    revision B: the operator would read it as a statement about source that has
    already been edited.  ``reload_pending`` without ``reload_refused`` means
    stale-and-unchecked; with it, stale-because-refused.
    """

    def __init__(
        self,
        package: str = PACKAGE,
        root: Path | str | None = None,
        timeout: float = PROBE_TIMEOUT,
        sweep=sweep_package_imports,
    ):
        self._package = package
        self._root = root
        self._timeout = timeout
        self._sweep = sweep
        self._lock = threading.Lock()
        self._refusal: dict | None = None

    def verify(self, source_revision: str) -> ImportFailure | None:
        """Return the failure that must block promoting ``source_revision``."""
        result = self._sweep(self._package, self._root, self._timeout)
        record = None
        if result.failure is not None:
            record = {
                "source": source_revision,
                "at": time.time(),
                **result.failure.as_dict(),
            }
        with self._lock:
            self._refusal = record
        return result.failure

    def refusal(self, source_revision: str) -> dict | None:
        with self._lock:
            record = self._refusal
        if record is None or record["source"] != source_revision:
            return None
        return dict(record)
