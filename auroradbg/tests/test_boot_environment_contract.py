# Copyright (c) 2026 Aurora Silicon

"""Every knob ABG hands to the child environment must be READ by something.

The lesson this file encodes: `--usb4-left` was recorded as a landed feature on
the strength of "the flag reaches the launcher environment". It does, and
nothing consumes it. The test written to prevent exactly that class asserted
`env["AURORADBG_USB4_LEFT"] == "1"` -- an assertion at the boundary the
*previous* bug happened to cross, not at the property that matters.

Reaching the environment CORRELATES with the feature working. Being consumed
IDENTIFIES it. This file asserts the second, for every variable at once, and
fails when a new knob is added without a consumer -- so it is a standing gate,
not a one-time sweep.
"""

import ast
import re
import subprocess
import unittest
from pathlib import Path

from auroradbg.boot import ENVIRONMENT_EXTERNAL_CONSUMERS, ENVIRONMENT_INERT
from auroradbg.config import Config

BOOT_SOURCE = Path(__file__).resolve().parents[1] / "src" / "auroradbg" / "boot.py"
WORKSPACE = Config.defaults().workspace

# Where code that ACTUALLY RUNS lives. Deliberately excludes every test tree:
# a test mentioning a variable is precisely the false positive that let the
# original defect through, so counting one would rebuild the bug inside the
# gate meant to catch it.
CONSUMER_ROOTS = (
    WORKSPACE / "m1n1",
    WORKSPACE / "mu",
    WORKSPACE / "AuroraSilicon" / "targets",
    WORKSPACE / "AuroraSilicon" / "tools",
    WORKSPACE / "AuroraSilicon" / "auroradbg" / "src",
)

# A read, in any language present in these trees: Python (`os.environ`, an
# `environment` mapping handed to a preload, `getenv`) or shell (`$VAR`,
# `${VAR}`). Writing is `env["VAR"] = ...` in boot.py, which is excluded by
# filename, so it never matches.
#
# Deliberately BROAD. An earlier version listed `environment.get` and
# `environment[` and missed `_flag(environment, "AURORADBG_USB3_LEFT")` in
# usb_handoff.py -- reporting a working knob as an orphan. That is the
# dangerous direction for this gate: the remedy it suggests is "declare it
# INERT", which would have written a false claim into the codebase about a
# feature that works. A missed orphan is caught by the next person to look; a
# false orphan actively manufactures a wrong record.
READ_PATTERNS = ("environ", "getenv", "$")


def env_writes() -> dict[str, int]:
    """Variables `_environment()` writes, found structurally.

    An AST walk over `env[...] = ...`, never a maintained list: a knob added
    tomorrow is audited tomorrow without anyone remembering to register it.
    """
    tree = ast.parse(BOOT_SOURCE.read_text(encoding="utf-8"))
    found: dict[str, int] = {}
    for node in ast.walk(tree):
        if not isinstance(node, ast.Assign):
            continue
        for target in node.targets:
            if (
                isinstance(target, ast.Subscript)
                and isinstance(target.value, ast.Name)
                and target.value.id == "env"
                and isinstance(target.slice, ast.Constant)
                and isinstance(target.slice.value, str)
            ):
                found.setdefault(target.slice.value, node.lineno)
    return found


def _grep(names, roots, extra_excludes=()) -> list[str]:
    """One traversal for all names.

    Per-name traversals cost 17 walks of a 4.3 GB Mu tree; a gate that is
    expensive gets deleted, so this is a single pass with an alternation.
    """
    command = [
        "grep", "-rnE", "--exclude-dir=__pycache__", "--exclude-dir=.git",
        "--exclude-dir=build", "--exclude-dir=.venv", "--binary-files=without-match",
    ]
    for pattern in extra_excludes:
        command.append(f"--exclude={pattern}")
    command.append("|".join(re.escape(name) for name in sorted(names)))
    command.extend(str(root) for root in roots if root.exists())
    result = subprocess.run(command, capture_output=True, text=True, timeout=90)
    return [line for line in result.stdout.splitlines() if line.strip()]


def is_running_code_read(line: str) -> bool:
    """Does this grep hit represent a read by code that actually runs?

    Test files are excluded deliberately and this is the crux of the whole
    gate: `AURORADBG_USB4_LEFT` was mentioned in this repository's own tests
    and in no running code. Counting a test as a consumer would rebuild the
    original defect inside its own countermeasure.
    """
    # Case-INSENSITIVE. Mu's test tree is `Tests/` with a capital T, so a
    # case-sensitive check silently admitted every Mu test as a consumer --
    # exactly the false-consumer hole this function exists to close. Caught by
    # the synthetic case below, not by any real variable, which is the point of
    # testing the mechanism rather than one example.
    lowered = line.lower()
    if "/tests/" in lowered or "/test/" in lowered:
        return False
    path = lowered.split(":", 1)[0]
    if Path(path).name.startswith("test_"):
        return False
    return any(pattern in line for pattern in READ_PATTERNS)


def consumer_index(names) -> dict[str, list[str]]:
    """Map each name to the lines that READ it in code that runs.

    `ENVIRONMENT_EXTERNAL_CONSUMERS` names are never searched. That is not an
    optimisation, it is correctness: a generic name like `PYTHONPATH` occurs
    thousands of times across these trees for reasons that have nothing to do
    with the variable ABG sets, so grep evidence about it would be measuring
    name collisions rather than consumption. Declaring the consumer explicitly
    is the only honest answer for those, which is what the table is for.
    """
    searched = sorted(set(names) - set(ENVIRONMENT_EXTERNAL_CONSUMERS))
    index: dict[str, list[str]] = {name: [] for name in searched}
    if not searched:
        return index
    for line in _grep(
        searched, CONSUMER_ROOTS,
        extra_excludes=("boot.py", "test_*.py", "*.pyc"),
    ):
        if not is_running_code_read(line):
            continue
        for name in searched:
            if name in line:
                index[name].append(line)
    return index


class EnvironmentContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.written = env_writes()
        cls.index = consumer_index(cls.written)
        cls.orphans = {
            name for name, hits in cls.index.items() if not hits
        }

    def test_the_writes_are_discovered_structurally(self):
        self.assertIn("AURORADBG_USB3_RIGHT", self.written)
        self.assertIn("AURORADBG_USB4_LEFT", self.written)
        self.assertGreaterEqual(len(self.written), 15)

    def test_known_working_knobs_are_still_seen_as_consumed(self):
        """Pins the detector against being narrowed into false orphans.

        Each of these has a real consumer that was verified by hand. If a
        future tightening of READ_PATTERNS stops seeing one, this fails here
        rather than in the orphan list -- where the suggested remedy would be
        to declare a working feature INERT.
        """
        for name in (
            "AURORADBG_USB3_LEFT",      # _flag(environment, ...) in usb_handoff
            "AURORADBG_USB3_RIGHT",     # environment.get in usb_handoff
            "AURORADBG_WIRELESS",       # environment.get in wireless_handoff
            "AURORADBG_DRIVERS",        # os.environ.get in windows_debug_preload
            "NTASI_ATCPHY_ARM_GUEST_USB3",
            "M1N1_DEVICE",              # "${M1N1_DEVICE:-}" in the launcher
            "WINDOWS_DEBUG_MODULE",     # launcher
        ):
            self.assertTrue(
                self.index.get(name),
                f"{name} has a hand-verified consumer but the detector no "
                f"longer sees it; READ_PATTERNS has been narrowed too far",
            )

    def test_every_variable_is_consumed_or_explicitly_declared_otherwise(self):
        declared = set(ENVIRONMENT_EXTERNAL_CONSUMERS) | set(ENVIRONMENT_INERT)

        undeclared = self.orphans - declared
        self.assertEqual(
            undeclared, set(),
            "these variables reach the child environment and are read by "
            "NOTHING that runs. A knob nobody consumes validates clean and "
            "silently does nothing. Wire it up, or declare it in "
            "boot.ENVIRONMENT_INERT with a reason: "
            f"{sorted(undeclared)}",
        )

    def test_a_declaration_cannot_rot_into_a_blanket_exemption(self):
        """An INERT entry for a variable that IS consumed must be deleted.

        Without this the table becomes a dumping ground and the gate stops
        meaning anything -- the failure mode of every exemption list. Applies
        to INERT only: EXTERNAL_CONSUMERS entries are unsearchable by
        construction, which is why they carry a written-out consumer instead.
        """
        stale = {
            name for name in ENVIRONMENT_INERT
            if name in self.index and self.index[name]
        }
        self.assertEqual(
            stale, set(),
            f"declared as unconsumed but a consumer exists; delete the entry: "
            f"{sorted(stale)}",
        )

    def test_every_declaration_carries_a_reason(self):
        for table in (ENVIRONMENT_EXTERNAL_CONSUMERS, ENVIRONMENT_INERT):
            for name, reason in table.items():
                self.assertTrue(reason.strip(), name)
                self.assertGreater(len(reason), 40, f"{name}: reason is a stub")

    def test_a_variable_is_never_in_both_tables(self):
        self.assertEqual(
            set(ENVIRONMENT_EXTERNAL_CONSUMERS) & set(ENVIRONMENT_INERT), set()
        )

    def test_a_test_file_never_counts_as_a_consumer(self):
        """The crux, asserted on the mechanism rather than on one variable.

        `AURORADBG_USB4_LEFT` used to demonstrate this: it appeared in this
        repository's own tests and in no running code. It has since been wired
        to a real consumer, so keying this test on that variable would have
        quietly become vacuous. The filter itself is what must hold.
        """
        src = "/x/auroradbg/src/auroradbg/usb_handoff.py:99: environment.get('V')"
        test = "/x/auroradbg/tests/test_usb4_profile.py:36: env['V'] == '1'"
        nested = "/x/mu/Tests/test_thing.py:1: os.environ['V']"
        comment = "/x/auroradbg/src/auroradbg/other.py:5: # V is unused"

        self.assertTrue(is_running_code_read(src))
        self.assertFalse(is_running_code_read(test))
        self.assertFalse(is_running_code_read(nested))
        self.assertFalse(is_running_code_read(comment))

    def test_no_consumer_root_is_itself_a_test_tree(self):
        for root in CONSUMER_ROOTS:
            self.assertNotIn("test", root.name.lower(), str(root))

    def test_the_known_inert_knobs_are_still_inert(self):
        """Named individually so that wiring one FAILS here and forces the
        entry to be deleted, rather than leaving a stale 'known broken' note
        outliving the breakage.

        `AURORADBG_USB4_LEFT` was here and graduated: it now has a real
        consumer in usb_handoff.verify_usb4_claim, so this test failed until
        its INERT entry was removed. That is the both-directions check doing
        its job on the first change after it existed.
        """
        self.assertIn("NTASI_ATCPHY_PIPE_POLICY", self.orphans)
        self.assertNotIn("AURORADBG_USB4_LEFT", self.orphans)


if __name__ == "__main__":
    unittest.main()
