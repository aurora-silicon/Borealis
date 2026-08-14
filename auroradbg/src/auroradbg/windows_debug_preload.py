"""Load legacy Windows kernel readers without their boot-time mutations.

The historical debugger mixed read-only kernel inspection with stage-2 maps,
MMIO hooks, and experimental patches at module scope.  ABG must never replay
those mutations into a running guest merely to inspect it.  This loader keeps
only imports, literal constants, and the transitive function/class definitions
needed by the managed diagnostic API.
"""

from __future__ import annotations

import ast
import os
from pathlib import Path


WINDOWS_READERS = (
    "win_modules", "win_cpu_states", "win_threads", "win_pnp", "win_irq", "win_proclist",
    "win_proc", "win_cmdline", "win_usermods", "win_vadmods", "win_trap",
    "win_exception_record", "win_usb_darts", "win_ans_liveness",
    "win_wireless_dart", "win_msi", "win_irq_arbiter", "win_aic_aliases",
    "win_ef", "win_capture_framebuffer", "win_push",
    # The AIC HAL-extension readers.  Both are pure reads (counters out of the
    # extension's .bss, and AIC MASK_SET/HW_STATE), so they belong here for the
    # same reason the rest do.  Omitting them made `abg windows debug
    # aic-halext` fail with "unavailable in the active preload", which reads as
    # a broken build rather than a missing allow-list entry -- and it is the
    # one reader that can explain a HAL that registers but never completes its
    # handoff.
    "win_msi_halext", "win_msi_aic_state",
)
BUILTIN_SOURCE = Path(__file__).with_name("windows_kernel_readers.py").resolve()


def _loaded_names(node: ast.AST) -> set[str]:
    return {
        item.id for item in ast.walk(node)
        if isinstance(item, ast.Name) and isinstance(item.ctx, ast.Load)
    }


def _constant_expression(node: ast.AST) -> bool:
    """Accept side-effect-free arithmetic constants skipped by literal_eval."""
    allowed = (
        ast.Constant, ast.Tuple, ast.List, ast.Set, ast.Dict,
        ast.BinOp, ast.UnaryOp,
        ast.Add, ast.Sub, ast.Mult, ast.Div, ast.FloorDiv, ast.Mod, ast.Pow,
        ast.LShift, ast.RShift, ast.BitOr, ast.BitXor, ast.BitAnd,
        ast.UAdd, ast.USub, ast.Invert,
    )
    return all(isinstance(item, allowed) for item in ast.walk(node))


def _assignment_names(node: ast.Assign | ast.AnnAssign) -> set[str]:
    targets = node.targets if isinstance(node, ast.Assign) else [node.target]
    return {
        item.id for target in targets for item in ast.walk(target)
        if isinstance(item, ast.Name)
    }


def load(
    namespace: dict, source: str | Path | None = None,
    *, repository: str | Path | None = None,
) -> dict:
    source = Path(source or BUILTIN_SOURCE).expanduser().resolve(strict=True)
    repository = Path(
        repository or os.environ.get("AURORADBG_DRIVERS", source.parents[1])
    ).expanduser().resolve(strict=True)
    tree = ast.parse(source.read_text(), filename=str(source))
    definitions = {
        node.name: node for node in tree.body
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))
    }
    wanted = {name for name in WINDOWS_READERS if name in definitions}
    pending = list(wanted)
    while pending:
        node = definitions[pending.pop()]
        for name in _loaded_names(node):
            if name in definitions and name not in wanted:
                wanted.add(name)
                pending.append(name)
    required_names = set().union(
        *(_loaded_names(definitions[name]) for name in wanted)
    ) if wanted else set()

    body: list[ast.stmt] = []
    for node in tree.body:
        if isinstance(node, (ast.Import, ast.ImportFrom)):
            if isinstance(node, ast.ImportFrom) and node.module == "__future__":
                continue
            body.append(node)
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            if node.name in wanted:
                body.append(node)
        elif isinstance(node, (ast.Assign, ast.AnnAssign)):
            value = node.value
            try:
                ast.literal_eval(value)
            except (ValueError, TypeError):
                if not (
                    _assignment_names(node) & required_names
                    and _constant_expression(value)
                ):
                    continue
            body.append(node)

    module = ast.Module(body=body, type_ignores=[])
    ast.fix_missing_locations(module)
    exec(compile(module, str(source), "exec"), namespace, namespace)
    # Repository/output policy belongs to ABG, not to the imported reader
    # snapshot. Set these after execution so stale literal defaults in an old
    # snapshot cannot overwrite the managed, checkout-agnostic locations.
    namespace.update({
        "_REPO": repository,
        "_OUT": repository / "build" / "debug-snapshots",
        "_PDB_GLOB": "build/**/ntkrnlmp.pdb",
        "_symbols": None,
    })
    loaded = sorted(name for name in WINDOWS_READERS if callable(namespace.get(name)))
    missing = sorted(set(WINDOWS_READERS) - set(loaded))
    return {
        "source": str(source), "repository": str(repository),
        "loaded": loaded, "missing": missing,
    }
