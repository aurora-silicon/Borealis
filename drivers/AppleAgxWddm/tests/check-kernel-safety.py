#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Structural gate on kernel-mode API choices in AppleAgxWddm.

WHY THIS EXISTS
---------------
Two of the properties this driver needs under HVCI cannot be expressed as a
compile-time assert, because the mistake is *calling the wrong function* rather
than getting a value wrong. A convention would not hold; this gate does.

  1. NON-EXECUTABLE MMIO. On ARM64, plain `MmMapIoSpace` maps the range
     **executable**. Under HVCI that is a W^X violation for a driver that maps
     eight MMIO apertures. `MmMapIoSpaceEx(pa, len, PAGE_READWRITE|PAGE_NOCACHE)`
     is the only acceptable form. The virtio-gpu prior art still uses the legacy
     call at its one site.

  2. NX POOL. `ExAllocatePool2` is non-executable by construction. The legacy
     `ExAllocatePoolWithTag` family is not, and is only remapped to NX when
     BOTH `POOL_NX_OPTIN` is defined AND
     `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)` has run. We do both, but the
     define-without-the-call combination is a real and common failure --
     protection that reads as present and is inert. Rather than depend on that
     pairing staying correct, this gate simply forbids the legacy family in our
     own code.

Note the division of labour, because it matters: `ExInitializeDriverRuntime` in
DriverEntry covers allocations made inside WDK header inlines we do not control
and which a source scan cannot see. This gate covers our own call sites. Neither
subsumes the other.

Run with `--selftest` to prove the gate actually fires.
"""

import re
import sys
from pathlib import Path

# (pattern, human explanation). Patterns are matched against source with
# comments and strings stripped, so prose mentioning a banned name is fine --
# which matters, because these names appear all over our own documentation.
BANNED = [
    (
        r"\bExAllocatePoolWithTag\b",
        "legacy pool API; use ExAllocatePool2(POOL_FLAG_NON_PAGED, ...) which "
        "is NX by construction",
    ),
    (
        r"\bExAllocatePoolWithQuotaTag\b",
        "legacy pool API; use ExAllocatePool2 with POOL_FLAG_USE_QUOTA",
    ),
    (
        r"\bExAllocatePoolWithTagPriority\b",
        "legacy pool API; use ExAllocatePool2",
    ),
    (
        r"\bExAllocatePool\s*\(",
        "obsolete pool API; use ExAllocatePool2",
    ),
    (
        r"(?<!Ex)\bMmMapIoSpace\s*\(",
        "plain MmMapIoSpace maps EXECUTABLE on ARM64; use MmMapIoSpaceEx with "
        "PAGE_READWRITE|PAGE_NOCACHE",
    ),
    (
        r"\bNonPagedPool\b(?!Nx)",
        "executable pool type; use NonPagedPoolNx, or POOL_FLAG_NON_PAGED with "
        "ExAllocatePool2",
    ),
    (
        r"\bMmAllocateContiguousMemory\s*\(",
        "maps executable; use MmAllocateContiguousMemorySpecifyCacheNode",
    ),
]

# Every MmMapIoSpaceEx call must carry these in its protection argument.
REQUIRED_MMIO_PROT = ("PAGE_READWRITE", "PAGE_NOCACHE")


def strip_comments_and_strings(text: str) -> str:
    """Blank out // and /* */ comments and string literals, preserving offsets
    so reported line numbers stay accurate."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        two = text[i : i + 2]
        if two == "//":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif two == "/*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(c if c == "\n" else " " for c in text[i:j]))
            i = j
        elif text[i] in "\"'":
            quote = text[i]
            j = i + 1
            while j < n and text[j] != quote:
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append("".join(c if c == "\n" else " " for c in text[i:j]))
            i = j
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def scan(paths) -> list:
    findings = []
    for path in paths:
        raw = path.read_text(encoding="utf-8", errors="replace")
        code = strip_comments_and_strings(raw)

        for pattern, why in BANNED:
            for m in re.finditer(pattern, code):
                line = code.count("\n", 0, m.start()) + 1
                findings.append(f"{path.name}:{line}: {m.group(0).strip()} -- {why}")

        # Positive check: MmMapIoSpaceEx must ask for RW + NOCACHE.
        for m in re.finditer(r"\bMmMapIoSpaceEx\s*\(", code):
            line = code.count("\n", 0, m.start()) + 1
            depth, j = 0, m.end() - 1
            while j < len(code):
                if code[j] == "(":
                    depth += 1
                elif code[j] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            args = code[m.end() : j]
            for need in REQUIRED_MMIO_PROT:
                if need not in args:
                    findings.append(
                        f"{path.name}:{line}: MmMapIoSpaceEx without {need} -- "
                        "MMIO must be mapped non-executable and uncached"
                    )
    return findings


def selftest() -> None:
    """Prove the gate fires. A guard nobody has seen fail is not a guard."""
    import tempfile

    bad = """
    void f(void) {
        void *p = ExAllocatePoolWithTag(NonPagedPool, 16, 'test');
        void *m = MmMapIoSpace(pa, 4096, MmNonCached);
        void *q = MmMapIoSpaceEx(pa, 4096, PAGE_READWRITE);
    }
    """
    good = """
    /* Prose may name ExAllocatePoolWithTag and MmMapIoSpace freely. */
    void f(void) {
        void *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, 16, 'test');
        void *m = MmMapIoSpaceEx(pa, 4096, PAGE_READWRITE | PAGE_NOCACHE);
        const char *s = "MmMapIoSpace(";
    }
    """
    with tempfile.TemporaryDirectory() as d:
        bad_p = Path(d) / "bad.c"
        bad_p.write_text(bad)
        good_p = Path(d) / "good.c"
        good_p.write_text(good)

        bad_findings = scan([bad_p])
        # ExAllocatePoolWithTag, NonPagedPool, MmMapIoSpace, and the
        # MmMapIoSpaceEx missing PAGE_NOCACHE.
        if len(bad_findings) < 4:
            print("kernel-safety: SELFTEST FAILED: gate did not fire on bad input")
            for f in bad_findings:
                print("   ", f)
            sys.exit(1)

        good_findings = scan([good_p])
        if good_findings:
            print("kernel-safety: SELFTEST FAILED: false positive on good input")
            for f in good_findings:
                print("   ", f)
            sys.exit(1)

    print(f"kernel-safety: selftest OK (fires on {len(bad_findings)} violations, "
          "silent on compliant source incl. comments and string literals)")


def main() -> None:
    if "--selftest" in sys.argv:
        selftest()
        return

    root = Path(__file__).resolve().parent.parent
    paths = sorted(
        [p for p in (root / "km").glob("*.[ch]")]
        + [p for p in (root / "core").glob("*.[ch]")]
    )
    if not paths:
        print("kernel-safety: FAIL: no sources found")
        sys.exit(1)

    findings = scan(paths)
    if findings:
        print("kernel-safety: FAIL")
        for f in findings:
            print("   ", f)
        sys.exit(1)

    print(f"kernel-safety: OK ({len(paths)} sources clean)")


if __name__ == "__main__":
    main()
