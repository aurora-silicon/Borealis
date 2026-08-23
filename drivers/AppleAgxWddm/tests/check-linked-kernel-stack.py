#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Reject unsafe ARM64 frames and direct call chains in the linked KMD."""

import argparse
import bisect
import re
import subprocess
import sys


def command(*args: str) -> str:
    return subprocess.check_output(args, text=True)


def symbols(map_text: str):
    by_address = {}
    for line in map_text.splitlines():
        match = re.match(
            r"\s+(?:0001|0005):[0-9A-Fa-f]+\s+(\S+)\s+"
            r"([0-9A-Fa-f]{16})\s+",
            line,
        )
        if match:
            by_address.setdefault(int(match.group(2), 16), match.group(1))
    return by_address


def frames(readobj_text: str):
    result = {}
    blocks = re.split(r"\n\s*RuntimeFunction \{", readobj_text)[1:]
    for block in blocks:
        address_match = re.search(r"\bFunction: 0x([0-9A-Fa-f]+)", block)
        if not address_match:
            continue
        address = int(address_match.group(1), 16)
        packed = re.search(r"\bFrameSize: (\d+)", block)
        if packed:
            result[address] = int(packed.group(1))
            continue
        prologue = re.search(r"\bPrologue \[(.*?)\n\s*\]", block, re.S)
        if not prologue:
            result[address] = 0
            continue
        body = prologue.group(1)
        size = sum(
            int(value, 0)
            for value in re.findall(
                r";\s*sub sp, #(0x[0-9A-Fa-f]+|\d+)", body
            )
        )
        size += sum(
            int(value, 0)
            for value in re.findall(
                r"\[sp,\s*#-(0x[0-9A-Fa-f]+|\d+)\]!", body
            )
        )
        result[address] = size
    return result


def call_graph(disassembly: str, starts):
    graph = {address: set() for address in starts}
    for line in disassembly.splitlines():
        match = re.match(
            r"\s*([0-9A-Fa-f]+):.*\bbl\s+0x([0-9A-Fa-f]+)\b", line
        )
        if not match:
            continue
        instruction = int(match.group(1), 16)
        target = int(match.group(2), 16)
        index = bisect.bisect_right(starts, instruction) - 1
        if index >= 0 and target in graph:
            graph[starts[index]].add(target)
    return graph


def maximum_chain(graph, frame_sizes, recursive_multipliers):
    visiting = set()
    memo = {}

    def visit(node):
        if node in memo:
            return memo[node]
        if node in visiting:
            raise RuntimeError(f"recursive direct call cycle at 0x{node:x}")
        visiting.add(node)
        own_size = frame_sizes.get(node, 0) * recursive_multipliers.get(node, 1)
        best_size = own_size
        best_path = [node]
        for child in graph[node]:
            if child == node:
                if node not in recursive_multipliers:
                    raise RuntimeError(
                        f"unbounded direct recursion at 0x{node:x}"
                    )
                continue
            child_size, child_path = visit(child)
            candidate = own_size + child_size
            if candidate > best_size:
                best_size = candidate
                best_path = [node] + child_path
        visiting.remove(node)
        memo[node] = (best_size, best_path)
        return memo[node]

    return max((visit(node) for node in graph), key=lambda item: item[0])


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--sys", required=True)
    parser.add_argument("--map", required=True)
    parser.add_argument("--readobj", required=True)
    parser.add_argument("--objdump", required=True)
    parser.add_argument("--frame-limit", type=lambda v: int(v, 0), default=0x1000)
    parser.add_argument("--chain-limit", type=lambda v: int(v, 0), default=0x2000)
    parser.add_argument(
        "--bounded-self-recursion", action="append", default=[],
        metavar="SYMBOL=DEPTH",
    )
    args = parser.parse_args()

    names = symbols(open(args.map, encoding="utf-8", errors="replace").read())
    if not names:
        sys.exit("linked-kernel-stack: no code symbols in linker map")
    frame_sizes = frames(command(args.readobj, "--unwind", args.sys))
    starts = sorted(names)
    too_large = [
        (size, names.get(address, f"0x{address:x}"))
        for address, size in frame_sizes.items()
        if size > args.frame_limit
    ]
    if too_large:
        size, name = max(too_large)
        sys.exit(
            f"linked-kernel-stack: {name} frame 0x{size:x} exceeds "
            f"0x{args.frame_limit:x}"
        )
    graph = call_graph(
        command(args.objdump, "-d", "--no-show-raw-insn", args.sys), starts
    )
    by_name = {name: address for address, name in names.items()}
    recursive_multipliers = {}
    for specification in args.bounded_self_recursion:
        name, separator, depth_text = specification.partition("=")
        if not separator or name not in by_name:
            sys.exit(
                f"linked-kernel-stack: invalid bounded recursion {specification}"
            )
        depth = int(depth_text, 0)
        if depth <= 0 or depth > 32:
            sys.exit(
                f"linked-kernel-stack: unsafe recursion depth {specification}"
            )
        recursive_multipliers[by_name[name]] = depth
    try:
        chain_size, path = maximum_chain(
            graph, frame_sizes, recursive_multipliers
        )
    except RuntimeError as error:
        sys.exit(f"linked-kernel-stack: {error}")
    path_names = " -> ".join(names.get(address, f"0x{address:x}") for address in path)
    if chain_size > args.chain_limit:
        sys.exit(
            f"linked-kernel-stack: direct chain 0x{chain_size:x} exceeds "
            f"0x{args.chain_limit:x}: {path_names}"
        )
    largest_address, largest_frame = max(
        frame_sizes.items(), key=lambda item: item[1]
    )
    print(
        "linked-kernel-stack: OK "
        f"(max-frame {names.get(largest_address, hex(largest_address))}="
        f"0x{largest_frame:x}, max-direct-chain=0x{chain_size:x})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
