#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Build a bootable WinPE RAM disk from a recipe, for any device.

WHY

There were ten of these, one per experiment, 1,800 lines: an AIC HAL canary, an
AIC HAL candidate, a recovery image, an ANS audit, an ANS installer, three
Wi-Fi variants, a readgate, a serial recovery. Normalised against each other
they differed by 242 to 440 lines, so they had drifted rather than merely been
copied, and every one of them said j414s in its name while none of the logic
was machine-specific.

They are all the same four steps:

    take a base WinPE image
    put some files in it
    make one of them the thing that runs at boot (winpeshl.ini)
    wrap the result in a FAT RAM disk the loader can chain

So that is what this does, and the differences live in tools/winpe/*.json.

    tools/winpe.py --list
    tools/winpe.py aic-hal-canary --device j414s
    tools/winpe.py ans-internal --device j414s --out build/my-image

DEVICE

--device selects the integration directory a recipe's paths resolve against, so
the same recipe builds for another Mac once that Mac has one. Nothing here
hardcodes a machine.
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
RECIPES = REPO / "tools" / "winpe"

# Where a device's integration inputs live. A recipe says
# "${integration}/ans-nvme/foo.cmd" and this resolves it.
DEVICES = {
    "j414s": {"integration": "integration/hardware/m2-pro",
              "description": "MacBook Pro (14/16-inch, M2 Pro, 2023)"},
    "j813": {"integration": "integration/hardware/m5",
             "description": "MacBook Air (M5, 2026)"},
}

REQUIRED_TOOLS = ("wimlib-imagex", "hdiutil", "python3")


class RecipeError(SystemExit):
    def __init__(self, message: str):
        super().__init__(f"winpe: {message}")


def tool(name: str) -> str:
    found = shutil.which(name)
    if not found:
        raise RecipeError(f"missing command: {name}")
    return found


def load(name: str) -> dict:
    path = RECIPES / f"{name}.json"
    if not path.is_file():
        known = ", ".join(sorted(p.stem for p in RECIPES.glob("*.json")))
        raise RecipeError(f"unknown recipe {name!r}; known: {known}")
    return json.loads(path.read_text(encoding="utf-8"))


def substitute(value: str, variables: dict[str, str]) -> str:
    """Expand ${name}, repeatedly: a recipe variable may reference another."""
    for _ in range(8):
        expanded = value
        for key, replacement in variables.items():
            expanded = expanded.replace(f"${{{key}}}", replacement)
        if expanded == value:
            return value
        value = expanded
    raise RecipeError(f"variable expansion did not settle: {value}")


def resolve(path: str, variables: dict[str, str]) -> Path:
    expanded = substitute(path, variables)
    candidate = Path(expanded)
    return candidate if candidate.is_absolute() else REPO / candidate


def crlf(source: Path, destination: Path, variables: dict[str, str]) -> None:
    """WinPE reads these; they must have CRLF line endings."""
    text = substitute(source.read_text(encoding="utf-8", errors="replace"), variables)
    destination.write_bytes(text.replace("\r\n", "\n").replace("\n", "\r\n").encode())


def build(recipe: dict, device: str, out: Path, variables: dict[str, str]) -> Path:
    base = resolve(recipe["base"], variables)
    if not base.is_file():
        raise RecipeError(f"base image not found: {base}\n"
                          "Build or download it first; see the recipe's `base`.")
    out.mkdir(parents=True, exist_ok=True)
    runtime = out / "runtime"
    runtime.mkdir(exist_ok=True)
    boot_wim = out / "boot.wim"

    # Export just the bootable image. The proven bases carry two, and the
    # second is 26 MiB that crosses USB on every iteration.
    image = str(recipe.get("base_image", 1))
    subprocess.run([tool("wimlib-imagex"), "export", str(base), image,
                    str(boot_wim), "--compress=LZX", "--boot", "--check"],
                   check=True, stdout=subprocess.DEVNULL)

    updates = []
    for payload in recipe["payloads"]:
        source = resolve(payload["src"], variables)
        if payload.get("render"):
            rendered = runtime / Path(payload["dst"]).name
            crlf(source, rendered, variables)
            source = rendered
        if not source.exists():
            if payload.get("optional"):
                continue
            raise RecipeError(f"payload not found: {source}")
        updates.append(f"add {source} {payload['dst']}")

    for name, body in (recipe.get("tags") or {}).items():
        tag = runtime / name
        tag.write_text(substitute(body, variables).replace("\n", "\r\n"))
        updates.append(f"add {tag} \\{name}")

    script = "\n".join(updates) + "\n"
    subprocess.run([tool("wimlib-imagex"), "update", str(boot_wim), "1", "--check"],
                   input=script, text=True, check=True, stdout=subprocess.DEVNULL)
    subprocess.run([tool("wimlib-imagex"), "verify", str(boot_wim)],
                   check=True, stdout=subprocess.DEVNULL)

    ramdisk = out / f"{out.name}.img"
    # The FAT wrapper needs the Windows setup tree it boots from and the BCD
    # that names the RAM disk. A recipe may pin them; otherwise the helper's own
    # defaults and the usual environment variables apply.
    env = dict(os.environ)
    for key, value in (recipe.get("ramdisk") or {}).items():
        env[key] = substitute(value, variables)
    env.setdefault("WINPE_FAT_SLACK_MIB", "32")
    result = subprocess.run([str(REPO / "tools" / "build-winpe-fat-ramdisk.sh"),
                             str(boot_wim), str(ramdisk)], env=env,
                            capture_output=True, text=True)
    if result.returncode:
        raise RecipeError(
            "FAT RAM disk step failed. It needs a Windows setup tree and a boot\n"
            "BCD; set WINDOWS_SETUP_TREE and WINPE_BOOT_BCD, or pin them in the\n"
            f"recipe's \"ramdisk\" block.\n\n{result.stderr.strip()}")
    return ramdisk


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("recipe", nargs="?")
    parser.add_argument("--device", default="j414s", choices=sorted(DEVICES))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--list", action="store_true")
    parser.add_argument("--set", action="append", default=[], metavar="KEY=VALUE",
                        help="override a recipe variable")
    args = parser.parse_args()

    if args.list:
        print("devices:")
        for name, spec in sorted(DEVICES.items()):
            print(f"  {name:8} {spec['description']}")
        print("\nrecipes:")
        for path in sorted(RECIPES.glob("*.json")):
            body = json.loads(path.read_text(encoding="utf-8"))
            print(f"  {path.stem:28} {body.get('description', '')}")
        return 0

    if not args.recipe:
        parser.error("name a recipe, or pass --list")

    recipe = load(args.recipe)
    variables = {
        "device": args.device,
        "integration": DEVICES[args.device]["integration"],
        "build": "build",
    }
    variables.update(recipe.get("variables", {}))
    for pair in args.set:
        key, _, value = pair.partition("=")
        variables[key] = value

    out = args.out or (REPO / "build" / f"{args.device}-{args.recipe}-winpe")
    for name in REQUIRED_TOOLS:
        tool(name)
    ramdisk = build(recipe, args.device, out, variables)
    print(f"{args.device} {args.recipe}: {ramdisk}")
    digest = subprocess.run(["shasum", "-a", "256", str(ramdisk)],
                            capture_output=True, text=True).stdout.split()[0]
    print(f"sha256={digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
