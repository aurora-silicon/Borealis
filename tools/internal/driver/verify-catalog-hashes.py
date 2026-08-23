#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Assert that a .cat actually covers the files shipped beside it.

WHY THIS EXISTS
===============

Three catalog-class failures landed on 2026-08-06 and every one of them built
cleanly, staged cleanly, and failed only at `pnputil` on the target -- minutes
of round trip after the build said "ready":

  - the AGX package shipped a .cat timestamped three hours older than its .sys,
    so the catalog covered the PREVIOUS binary;
  - the AgxWddm INF named two DLLs the package never staged;
  - the AppleSdhc package shipped no .cat at all.

A catalog is a detached list of file hashes.  Nothing else in the build chain
checks that those hashes are the hashes of the bytes actually being shipped,
and a catalog covering a stale binary is indistinguishable from a correct one
until Windows rejects it.

HOW IT CHECKS, AND THE MISTAKE IT ALREADY MADE
==============================================

The first version of this gate computed a flat SHA-256 of each file and looked
for it in the catalog.  That is WRONG for PE files and it failed a package that
was actually correct: a catalog stores the AUTHENTICODE digest of a PE, which
deliberately excludes the checksum field, the certificate table directory entry
and the attribute certificate table, so it is never equal to the flat file
hash of a signed binary.  A gate that fails a good package is as harmful as one
that cannot fail -- it teaches people to skip it.

So:

  * PE files (MZ magic) are verified with `osslsigncode verify -catalog`, which
    does the Authenticode arithmetic properly.  Two things must hold: the tool
    must report "File is signed in catalog", and the current and calculated
    message digests must match.  The trust-chain result is deliberately NOT
    required -- these are WDK test certificates with no local issuer, and
    demanding a clean chain here would fail every package this repo builds.
  * Non-PE files (an .inf) use the flat SHA-256, which is what makecat stores
    for them; the digest must appear in the catalog as raw bytes.
  * Every file must be older than the catalog.  That is the exact shape of the
    AGX failure and no digest check catches it on its own, because a catalog
    generated from the same bytes at an earlier time still matches.
"""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import sys


def digest(path: str) -> bytes:
    hasher = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            hasher.update(block)
    return hasher.digest()


def is_pe(path: str) -> bool:
    with open(path, "rb") as handle:
        return handle.read(2) == b"MZ"


def verify_pe_against_catalog(catalog: str, member: str) -> list[str]:
    signer = os.environ.get("OSSLSIGNCODE") or shutil.which("osslsigncode")
    if not signer:
        return [f"{os.path.basename(member)}: osslsigncode not found; "
                "cannot verify a PE against a catalog"]

    result = subprocess.run(
        [signer, "verify", "-catalog", catalog, "-in", member],
        capture_output=True, text=True,
    )
    output = result.stdout + result.stderr
    name = os.path.basename(member)
    failures: list[str] = []

    if "File is signed in catalog" not in output:
        failures.append(
            f"{name}: osslsigncode does not find it in the catalog "
            "-- the catalog covers different bytes than the ones being shipped"
        )

    current = re.search(r"Current message digest\s*:\s*([0-9A-Fa-f]+)", output)
    calculated = re.search(r"Calculated message digest\s*:\s*([0-9A-Fa-f]+)", output)
    if not current or not calculated:
        failures.append(f"{name}: could not read the digest comparison from "
                        "osslsigncode output")
    elif current.group(1).upper() != calculated.group(1).upper():
        failures.append(
            f"{name}: catalog digest {current.group(1)} != computed "
            f"{calculated.group(1)}"
        )

    return failures


def main() -> int:
    if len(sys.argv) < 3:
        print("usage: verify-catalog-hashes.py <catalog.cat> <file> [file...]",
              file=sys.stderr)
        return 2

    catalog_path = sys.argv[1]
    members = sys.argv[2:]

    if not os.path.isfile(catalog_path):
        print(f"FAIL: catalog does not exist: {catalog_path}", file=sys.stderr)
        return 1

    catalog = open(catalog_path, "rb").read()
    if not catalog:
        print(f"FAIL: catalog is empty: {catalog_path}", file=sys.stderr)
        return 1

    catalog_mtime = os.path.getmtime(catalog_path)
    failures: list[str] = []
    covered: list[tuple[str, str]] = []

    for member in members:
        name = os.path.basename(member)
        if not os.path.isfile(member):
            failures.append(f"{name}: file does not exist")
            continue

        if is_pe(member):
            member_failures = verify_pe_against_catalog(catalog_path, member)
            failures.extend(member_failures)
            covered.append((name, "authenticode" if not member_failures else "FAILED"))
        else:
            raw = digest(member)
            if raw not in catalog:
                failures.append(
                    f"{name}: SHA-256 {raw.hex()} is not in the catalog "
                    "-- the catalog covers different bytes than the ones "
                    "being shipped"
                )
                covered.append((name, "FAILED"))
            else:
                covered.append((name, f"sha256 {raw.hex()}"))

        if os.path.getmtime(member) > catalog_mtime + 1:
            failures.append(
                f"{name}: is NEWER than the catalog "
                "-- the catalog was generated before this file was last written"
            )

    if failures:
        print(f"catalog: {catalog_path}", file=sys.stderr)
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    print(f"catalog {os.path.basename(catalog_path)} covers "
          f"{len(members)} file(s):")
    for name, how in covered:
        print(f"  {name:24} {how}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
