#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Resolve a VKFAULT trace from the guest into file:line on the build host.

The target prints `<module>+<RVA>` frames (see vkfault.h) precisely because it
cannot symbolize them: the DLLs it runs are stripped, and it has no Mesa
sources. This script closes that loop offline.

    ssh j414s 'cmd /c "C:\\NTASI\\vulkan\\vkcompute-arm64.exe -v"' > fault.txt
    gpu/vktests/symbolize-fault.py fault.txt

`<module>+<RVA>` is chosen over raw addresses on purpose: it is invariant under
ASLR, so the trace stays valid across runs and reboots.

llvm-symbolizer wants ImageBase+RVA for PE images, not the bare RVA (verified
against a known export: 0x180000000 + 0xD4EEC resolves to
vk_icdNegotiateLoaderICDInterfaceVersion, while 0xD4EEC resolves to nothing).
ImageBase is read from each image's own optional header rather than assumed.

IMPORTANT: the symbol file must be the *same build* as the DLL that was
deployed. A trace symbolized against a different build is worse than no trace,
so pass --symbols explicitly when more than one build is on disk.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import struct
import subprocess
import sys


FRAME = re.compile(r"^\s*(?:#\d+\s+|pc=\S+\s+)([A-Za-z0-9_.+-]+\.(?:dll|exe))\+0x([0-9a-fA-F]+)")

# Where each module's unstripped twin lives, relative to the repository root.
SYMBOL_GLOBS = {
    "vulkan_asahi.dll": [
        "build/honeykrisp-windows/*/symbols/vulkan_asahi.unstripped.dll",
        "build/honeykrisp-d3dkmt-windows/*/symbols/vulkan_asahi.unstripped.dll",
    ],
    "vulkan-1.dll": ["build/vulkan-loader-windows/*/symbols/vulkan-1.unstripped.dll"],
    "d3d11.dll": ["build/dxvk-d3d11-windows/*/symbols/d3d11.unstripped.dll"],
    "dxgi.dll": ["build/dxvk-d3d11-windows/*/symbols/dxgi.unstripped.dll"],
    "AuroraD3D11.dll": ["build/d3d10umd-*-windows/*/symbols/AuroraD3D11.unstripped.dll"],
    "vkcompute-arm64.exe": ["gpu/vktests/vkcompute-arm64.unstripped.exe"],
    "vkcube-arm64.exe": ["gpu/vktests/vkcube-arm64.unstripped.exe"],
}


def image_base(path: pathlib.Path) -> int:
    data = path.read_bytes()
    if data[:2] != b"MZ":
        raise ValueError(f"not a PE image: {path}")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe : pe + 4] != b"PE\0\0":
        raise ValueError(f"invalid PE header: {path}")
    optional = pe + 24
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic != 0x20B:
        raise ValueError(f"not a PE32+ image: {path}")
    return struct.unpack_from("<Q", data, optional + 24)[0]


def find_symbols(root: pathlib.Path, module: str,
                 override: pathlib.Path | None) -> pathlib.Path | None:
    if override is not None:
        candidate = override / module.replace(".dll", ".unstripped.dll").replace(
            ".exe", ".unstripped.exe")
        return candidate if candidate.is_file() else None
    matches: list[pathlib.Path] = []
    for pattern in SYMBOL_GLOBS.get(module, []):
        matches.extend(sorted(root.glob(pattern)))
    if not matches:
        return None
    if len(matches) > 1:
        print(f"note: {len(matches)} symbol candidates for {module}; using "
              f"{matches[0]} -- pass --symbols if that is the wrong build",
              file=sys.stderr)
    return matches[0]


def symbolize(symbolizer: str, image: pathlib.Path, rvas: list[int]) -> list[str]:
    base = image_base(image)
    query = "\n".join(f"0x{base + rva:x}" for rva in rvas)
    proc = subprocess.run(
        [symbolizer, f"--obj={image}", "--demangle", "--functions=short",
         "--inlines"],
        input=query, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        return ["<symbolizer failed: " + proc.stderr.strip() + ">"] * len(rvas)
    # llvm-symbolizer separates each query's answer with a blank line.
    return [block.strip() for block in proc.stdout.split("\n\n")]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("trace", nargs="?", type=pathlib.Path,
                        help="file containing the VKFAULT block (default stdin)")
    parser.add_argument("--symbols", type=pathlib.Path,
                        help="directory of *.unstripped.* files to use for every "
                             "module (overrides the built-in search)")
    parser.add_argument("--symbolizer",
                        default="/opt/homebrew/opt/llvm/bin/llvm-symbolizer")
    args = parser.parse_args()

    root = pathlib.Path(__file__).resolve().parents[2]
    text = (args.trace.read_text(encoding="utf-8", errors="replace")
            if args.trace else sys.stdin.read())

    frames: list[tuple[str, str, int]] = []
    for line in text.splitlines():
        match = FRAME.match(line)
        if match:
            frames.append((line.rstrip(), match.group(1), int(match.group(2), 16)))

    if not frames:
        print("no VKFAULT frames found (expected lines like "
              "'#00 vulkan_asahi.dll+0x1a2b3c')", file=sys.stderr)
        return 1

    # One symbolizer invocation per module rather than per frame.
    by_module: dict[str, list[int]] = {}
    for _, module, rva in frames:
        by_module.setdefault(module, []).append(rva)

    resolved: dict[tuple[str, int], str] = {}
    for module, rvas in by_module.items():
        image = find_symbols(root, module, args.symbols)
        if image is None:
            for rva in rvas:
                resolved[(module, rva)] = "<no symbols for this module>"
            continue
        answers = symbolize(args.symbolizer, image, rvas)
        for rva, answer in zip(rvas, answers):
            resolved[(module, rva)] = answer or "??"

    for raw, module, rva in frames:
        print(raw)
        answer = resolved.get((module, rva), "??")
        for answer_line in answer.splitlines():
            print(f"        {answer_line}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
