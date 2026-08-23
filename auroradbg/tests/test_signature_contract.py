# Copyright (c) 2026 Aurora Silicon

"""Static keyword/signature cross-check over ABG's own call sites.

This catches what neither parsing nor importing can.  A call site that passes a
keyword its target does not accept parses fine, imports fine, and raises
``TypeError`` only when that path executes -- which, for a boot or recovery
path, means at the worst possible moment.  The reload guard's import sweep runs
module bodies; it never runs `boot.start(...)`.

The checker resolves a call target only when it can *prove* what is being
called, and reports nothing otherwise.  Three provable shapes cover ABG's
layering:

1. ``helper(...)`` -- a module-level function or class defined in this package
   or imported from it by name;
2. ``self.method(...)`` -- resolved against the enclosing class and any base
   classes that are themselves defined in this package;
3. ``self.attribute.method(...)`` -- where every assignment to
   ``self.attribute`` anywhere in the class constructs a class defined in this
   package.  This is the shape the service/boot/mu/m1n1 layering is built from,
   and the shape the historical defect took.

Anything else -- a stdlib call, a parameter, a value read from a dict, an
attribute with more than one possible type -- is deliberately unresolved.  A
checker that guessed would produce findings on ``subprocess.run(...)`` because
some class in this package also has a ``run`` method, and a checker nobody
trusts gets deleted.
"""

import ast
import shutil
import tempfile
import textwrap
import unittest
from dataclasses import dataclass
from pathlib import Path

from auroradbg.reload_guard import package_root

PACKAGE = "auroradbg"
PACKAGE_DIR = package_root() / PACKAGE


@dataclass(frozen=True)
class Finding:
    module: str
    line: int
    call: str
    target: str
    detail: str

    def __str__(self) -> str:
        return f"{self.module}:{self.line}: {self.call} -> {self.target}: {self.detail}"


@dataclass(frozen=True)
class Signature:
    """A callable's parameter contract, with any bound receiver removed."""

    posonly: tuple[str, ...]
    positional: tuple[str, ...]
    keyword_only: tuple[str, ...]
    has_vararg: bool
    has_kwarg: bool

    @classmethod
    def of(cls, node: ast.FunctionDef | ast.AsyncFunctionDef, *, bound: bool):
        args = node.args
        posonly = [a.arg for a in args.posonlyargs]
        positional = [a.arg for a in args.args]
        if bound:
            if posonly:
                posonly = posonly[1:]
            elif positional:
                positional = positional[1:]
        return cls(
            tuple(posonly), tuple(positional),
            tuple(a.arg for a in args.kwonlyargs),
            args.vararg is not None, args.kwarg is not None,
        )

    @classmethod
    def of_dataclass(cls, node: ast.ClassDef):
        fields = [
            item.target.id for item in node.body
            if isinstance(item, ast.AnnAssign) and isinstance(item.target, ast.Name)
            and not item.target.id.startswith("__")
        ]
        return cls((), tuple(fields), (), False, False)

    @property
    def max_positional(self) -> int:
        return len(self.posonly) + len(self.positional)

    def check(self, call: ast.Call) -> list[str]:
        problems = []
        by_keyword = set(self.positional) | set(self.keyword_only)
        supplied = [arg for arg in call.args if not isinstance(arg, ast.Starred)]
        starred = len(supplied) != len(call.args)
        bound_positionally = set(
            (self.posonly + self.positional)[: len(supplied)]
        )
        for keyword in call.keywords:
            if keyword.arg is None:
                continue
            if keyword.arg in bound_positionally and not starred:
                problems.append(
                    f"{keyword.arg!r} is already supplied positionally"
                )
            elif keyword.arg in by_keyword:
                continue
            elif self.has_kwarg:
                continue
            elif keyword.arg in self.posonly:
                problems.append(f"{keyword.arg!r} is positional-only")
            else:
                accepted = ", ".join(sorted(by_keyword)) or "no keyword parameters"
                problems.append(
                    f"unknown keyword {keyword.arg!r}; accepts {accepted}"
                )
        if not starred and not self.has_vararg and len(supplied) > self.max_positional:
            problems.append(
                f"{len(supplied)} positional arguments but at most "
                f"{self.max_positional} accepted"
            )
        return problems


def _decorators(node) -> set[str]:
    names = set()
    for item in getattr(node, "decorator_list", []):
        target = item.func if isinstance(item, ast.Call) else item
        while isinstance(target, ast.Attribute):
            target = target.value
        if isinstance(target, ast.Name):
            names.add(target.id)
    return names


class PackageSignatures:
    """Definitions and import bindings for every module in the package."""

    def __init__(self, package_dir: Path, package: str = PACKAGE):
        self.package = package
        self.trees: dict[str, ast.Module] = {}
        self.definitions: dict[str, dict[str, ast.AST]] = {}
        self.bindings: dict[str, dict[str, tuple[str, str]]] = {}
        for path in sorted(package_dir.glob("*.py")):
            name = f"{package}.{path.stem}"
            tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
            self.trees[name] = tree
            self.definitions[name] = {
                node.name: node for node in tree.body
                if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))
            }
            self.bindings[name] = self._bindings(tree, name)

    def _bindings(self, tree: ast.Module, module: str) -> dict[str, tuple[str, str]]:
        bindings = {}
        for node in ast.walk(tree):
            if not isinstance(node, ast.ImportFrom) or node.module is None:
                if not isinstance(node, ast.ImportFrom):
                    continue
            if isinstance(node, ast.ImportFrom):
                if node.level == 1 and node.module:
                    source = f"{self.package}.{node.module}"
                elif node.level == 0 and node.module and node.module.startswith(
                    f"{self.package}."
                ):
                    source = node.module
                else:
                    continue
                for alias in node.names:
                    bindings[alias.asname or alias.name] = (source, alias.name)
        return bindings

    def lookup(self, module: str, name: str) -> tuple[str, ast.AST] | None:
        node = self.definitions.get(module, {}).get(name)
        if node is not None:
            return module, node
        target = self.bindings.get(module, {}).get(name)
        if target is None:
            return None
        source, original = target
        node = self.definitions.get(source, {}).get(original)
        return None if node is None else (source, node)

    def methods(self, module: str, node: ast.ClassDef) -> tuple[dict[str, tuple[str, ast.AST]], bool]:
        """Methods of ``node``, and whether the class hierarchy is fully known."""
        found: dict[str, tuple[str, ast.AST]] = {}
        complete = True
        for item in node.body:
            if isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)):
                if "property" in _decorators(item):
                    continue
                found.setdefault(item.name, (module, item))
        for base in node.bases:
            if not isinstance(base, ast.Name):
                complete = False
                continue
            resolved = self.lookup(module, base.id)
            if resolved is None or not isinstance(resolved[1], ast.ClassDef):
                complete = False
                continue
            inherited, inherited_complete = self.methods(resolved[0], resolved[1])
            complete = complete and inherited_complete
            for name, value in inherited.items():
                found.setdefault(name, value)
        return found, complete

    def attribute_types(self, module: str, node: ast.ClassDef) -> dict[str, tuple[str, ast.ClassDef]]:
        """``self.x`` attributes whose type is unambiguous across the class.

        Any assignment that is not a construction of a class defined in this
        package poisons the attribute: proving one branch says nothing about
        the others.
        """
        candidates: dict[str, set] = {}
        for assignment in ast.walk(node):
            if isinstance(assignment, ast.Assign):
                targets = assignment.targets
            elif isinstance(assignment, (ast.AnnAssign, ast.AugAssign)):
                targets = [assignment.target]
            else:
                continue
            for target in targets:
                if not (
                    isinstance(target, ast.Attribute)
                    and isinstance(target.value, ast.Name)
                    and target.value.id == "self"
                ):
                    continue
                value = assignment.value
                resolved = None
                if isinstance(value, ast.Call) and isinstance(value.func, ast.Name):
                    found = self.lookup(module, value.func.id)
                    if found is not None and isinstance(found[1], ast.ClassDef):
                        resolved = found
                candidates.setdefault(target.attr, set()).add(resolved)
        return {
            name: next(iter(values))
            for name, values in candidates.items()
            if len(values) == 1 and next(iter(values)) is not None
        }

    def signature(self, module: str, node: ast.AST, *, bound: bool) -> Signature | None:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            decorators = _decorators(node)
            if decorators - {"staticmethod", "classmethod", "property"}:
                return None
            if "staticmethod" in decorators:
                bound = False
            return Signature.of(node, bound=bound)
        if isinstance(node, ast.ClassDef):
            methods, complete = self.methods(module, node)
            initializer = methods.get("__init__")
            if initializer is not None:
                return self.signature(initializer[0], initializer[1], bound=True)
            if not complete:
                return None
            if "dataclass" in _decorators(node) and not node.bases:
                return Signature.of_dataclass(node)
            return None
        return None


class _CallVisitor(ast.NodeVisitor):
    def __init__(self, signatures: PackageSignatures, module: str):
        self.signatures = signatures
        self.module = module
        self.classes: list[ast.ClassDef] = []
        self.findings: list[Finding] = []

    def visit_ClassDef(self, node: ast.ClassDef):
        self.classes.append(node)
        self.generic_visit(node)
        self.classes.pop()

    def visit_Call(self, node: ast.Call):
        self.generic_visit(node)
        resolved = self._resolve(node.func)
        if resolved is None:
            return
        description, module, target, bound = resolved
        signature = self.signatures.signature(module, target, bound=bound)
        if signature is None:
            return
        for problem in signature.check(node):
            self.findings.append(Finding(
                module=self.module, line=node.lineno,
                call=ast.unparse(node.func), target=description, detail=problem,
            ))

    def _resolve(self, func: ast.AST):
        if isinstance(func, ast.Name):
            found = self.signatures.lookup(self.module, func.id)
            if found is None:
                return None
            module, node = found
            return f"{module}.{func.id}", module, node, False
        if not isinstance(func, ast.Attribute) or not self.classes:
            return None
        owner = self.classes[-1]
        value = func.value
        if isinstance(value, ast.Name) and value.id in ("self", "cls"):
            methods, _ = self.signatures.methods(self.module, owner)
            entry = methods.get(func.attr)
            if entry is None:
                return None
            module, node = entry
            return f"{owner.name}.{func.attr}", module, node, True
        if (
            isinstance(value, ast.Attribute)
            and isinstance(value.value, ast.Name)
            and value.value.id == "self"
        ):
            types = self.signatures.attribute_types(self.module, owner)
            entry = types.get(value.attr)
            if entry is None:
                return None
            module, node = entry
            methods, _ = self.signatures.methods(module, node)
            target = methods.get(func.attr)
            if target is None:
                return None
            return f"{node.name}.{func.attr}", target[0], target[1], True
        return None


def check_package(package_dir: Path, package: str = PACKAGE) -> list[Finding]:
    signatures = PackageSignatures(package_dir, package)
    findings: list[Finding] = []
    for module, tree in signatures.trees.items():
        visitor = _CallVisitor(signatures, module)
        visitor.visit(tree)
        findings.extend(visitor.findings)
    return findings


def check_source(source: str) -> list[Finding]:
    """Run the checker over a one-module synthetic package."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory) / PACKAGE
        root.mkdir()
        (root / "__init__.py").write_text("", encoding="utf-8")
        (root / "sample.py").write_text(textwrap.dedent(source), encoding="utf-8")
        return check_package(root)


class SignatureCheckerTests(unittest.TestCase):
    def test_detects_an_unknown_keyword_through_a_self_attribute(self):
        findings = check_source("""
            class Engine:
                def validate(self, profile, *, usb3_left=False):
                    return profile

            class Service:
                def __init__(self):
                    self.engine = Engine()

                def prepare(self):
                    return self.engine.validate("p", usb3_left=True, usb4_left=True)
        """)

        self.assertEqual(len(findings), 1, findings)
        self.assertIn("unknown keyword 'usb4_left'", findings[0].detail)
        self.assertEqual(findings[0].target, "Engine.validate")

    def test_detects_an_unknown_keyword_on_a_module_level_function(self):
        findings = check_source("""
            def helper(value, *, retries=0):
                return value

            def caller():
                return helper(1, retry=3)
        """)

        self.assertEqual(len(findings), 1, findings)
        self.assertIn("unknown keyword 'retry'", findings[0].detail)

    def test_detects_an_unknown_keyword_on_an_inherited_method(self):
        findings = check_source("""
            class Base:
                def emit(self, kind, detail=None):
                    return kind

            class Child(Base):
                def go(self):
                    return self.emit("x", details=None)
        """)

        self.assertEqual(len(findings), 1, findings)
        self.assertIn("unknown keyword 'details'", findings[0].detail)

    def test_detects_too_many_positional_arguments(self):
        findings = check_source("""
            def helper(value):
                return value

            def caller():
                return helper(1, 2)
        """)

        self.assertEqual(len(findings), 1, findings)
        self.assertIn("at most 1 accepted", findings[0].detail)

    def test_a_keyword_absorbed_by_kwargs_is_accepted(self):
        self.assertEqual(check_source("""
            def helper(value, **options):
                return value

            def caller():
                return helper(1, anything=3)
        """), [])

    def test_a_starred_call_suppresses_the_positional_count_check(self):
        self.assertEqual(check_source("""
            def helper(value):
                return value

            def caller(items):
                return helper(*items)
        """), [])

    def test_an_ambiguous_attribute_type_is_never_resolved(self):
        """One proven branch says nothing about the others."""
        self.assertEqual(check_source("""
            class Engine:
                def validate(self, profile):
                    return profile

            class Service:
                def __init__(self, stub=None):
                    self.engine = Engine()
                    if stub is not None:
                        self.engine = stub

                def prepare(self):
                    return self.engine.validate("p", anything=1)
        """), [])

    def test_a_shadowed_stdlib_call_is_never_resolved(self):
        """`subprocess.run(capture_output=...)` must not be flagged just
        because some class in the package also defines `run`."""
        self.assertEqual(check_source("""
            import subprocess

            class Runner:
                def run(self, command):
                    return command

                def go(self):
                    return subprocess.run(["ls"], capture_output=True, check=True)
        """), [])

    def test_a_dataclass_constructor_is_checked_from_its_fields(self):
        findings = check_source("""
            from dataclasses import dataclass

            @dataclass(frozen=True)
            class Point:
                x: int
                y: int

            def caller():
                return Point(x=1, z=2)
        """)

        self.assertEqual(len(findings), 1, findings)
        self.assertIn("unknown keyword 'z'", findings[0].detail)


class PackageSignatureContractTests(unittest.TestCase):
    def test_no_call_site_in_the_package_passes_an_unaccepted_keyword(self):
        findings = check_package(PACKAGE_DIR)

        self.assertEqual(findings, [], "\n".join(str(f) for f in findings))

    def test_the_checker_catches_the_historical_defect_on_real_source(self):
        """Remove `usb4_left` from BootManager.validate on a copy of the real
        tree: service.py's forwarding call must be reported.  This is the exact
        shape that parses, imports, and only fails when a boot is prepared."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / PACKAGE
            shutil.copytree(
                PACKAGE_DIR, root, ignore=shutil.ignore_patterns("__pycache__")
            )
            boot = root / "boot.py"
            source = boot.read_text(encoding="utf-8")
            # Locate the parameter structurally.  A text replace would delete
            # whichever `usb4_left: bool = False,` came first -- which is a
            # different method, in a different file's caller, and would prove
            # something other than the cross-module case claimed here.
            tree = ast.parse(source)
            manager = next(
                node for node in tree.body
                if isinstance(node, ast.ClassDef) and node.name == "BootManager"
            )
            validate = next(
                node for node in manager.body
                if isinstance(node, ast.FunctionDef) and node.name == "validate"
            )
            parameter = next(
                arg for arg in validate.args.kwonlyargs if arg.arg == "usb4_left"
            )
            lines = source.splitlines(keepends=True)
            self.assertIn("usb4_left", lines[parameter.lineno - 1])
            del lines[parameter.lineno - 1]
            boot.write_text("".join(lines), encoding="utf-8")

            findings = check_package(root)

            offenders = {f.module for f in findings}
            self.assertIn(f"{PACKAGE}.service", offenders, findings)
            self.assertTrue(
                any("usb4_left" in f.detail for f in findings), findings
            )


if __name__ == "__main__":
    unittest.main()
