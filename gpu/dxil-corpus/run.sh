#!/bin/sh
# Copyright (c) 2026 Aurora Silicon

# gpu/dxil-corpus/run.sh -- compile all 8 corpus shaders through dxil2agx and
# print a reproducible PASS/FAIL score with instruction counts.
#
# This is a *compile-only* check, matching dxil2agx's own scope: it never
# opens a GPU device and never executes anything (see
# gpu/d3d12-agx/dxil2agx/README.md, "No execution"). For actual execution
# results on real hardware, see golden/*.golden and gpu/vkprobe/d3dgolden.c.
#
# A shader only counts as PASS if:
#   1. dxil2agx (DXIL -> SPIR-V -> NIR -> AGX) exits zero and produces a
#      non-empty AGX binary + disassembly.
#   2. The disassembly parses into at least one recognizable AGX instruction
#      line (not just a stop/trap).
#   3. It contains the specific instruction class(es) that shader is meant to
#      exercise (see SIG_* below) -- e.g. 04_cs_atomics must show a real
#      `atomic` instruction, not just "compiled to something". A shader that
#      compiles to plausible-looking but semantically-wrong code is a FAIL,
#      not a PASS -- see README.md, "Interpreting future scores".
#
# Compiled output is written to agx/*.agx.bin and disasm-agx/*.agx.txt
# (replacing the stale pre-fix baseline captured there), plus a full
# dxil2agx log per shader in disasm-agx/*.log.
#
# Target-GPU choice for shaders with atomics (04_cs_atomics): dxil2agx (via
# spirv2agx) hard-requires an explicit --g13x-coherency=yes|no for any shader
# containing an atomic op, since the correct value genuinely depends on the
# target part and has no safe default (see spirv2agx_cli.c and
# docs/driver-porting-map.md, "Silicon generations"). This corpus run passes
# --g13x-coherency=no, which encodes "base M1 (T8103) / single-die, non-Ultra"
# as this corpus's baseline target -- i.e. the *simplest* member of this
# project's own target matrix, not "no G13 target". Compiling this same
# corpus for M1 Pro/Max (G13 multi-cluster) or any Ultra part instead needs
# --g13x-coherency=yes; see docs/driver-porting-map.md for the full matrix.
#
# Usage: gpu/dxil-corpus/run.sh
#
# Requires both dxil2agx sub-tools already built -- see
# gpu/d3d12-agx/dxil2agx/README.md's "Build" section -- and, on this
# machine, the mesa-venv/llvm PATH prefix that build documents:
#   export PATH=$TOOLCHAINS/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$PATH

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
DXIL2AGX="$SCRIPT_DIR/../d3d12-agx/dxil2agx/dxil2agx"
DXIL2SPIRV="$SCRIPT_DIR/../d3d12-agx/dxil2agx/tools/dxil2spirv/build/dxil2spirv"
SPIRV2AGX="$SCRIPT_DIR/../d3d12-agx/dxil2agx/tools/spirv2agx/build/spirv2agx"

DXIL_DIR="$SCRIPT_DIR/dxil"
AGX_DIR="$SCRIPT_DIR/agx"
DISASM_DIR="$SCRIPT_DIR/disasm-agx"

if [ ! -x "$DXIL2SPIRV" ]; then
	echo "error: $DXIL2SPIRV not built. See gpu/d3d12-agx/dxil2agx/README.md (Build, step 1)." >&2
	exit 1
fi
if [ ! -x "$SPIRV2AGX" ]; then
	echo "error: $SPIRV2AGX not built. See gpu/d3d12-agx/dxil2agx/README.md (Build, step 2)." >&2
	exit 1
fi

mkdir -p "$AGX_DIR" "$DISASM_DIR"

# A generic "this looks like a real disassembled AGX instruction" line match:
# leading offset, hex encoding, then a lowercase mnemonic. Deliberately not a
# fixed mnemonic allowlist (unlike tests/run_tests.sh's fixture suite) since
# this corpus is specifically meant to exercise mnemonics that suite never
# sees (atomic, lstore/lload, simd, smpf, ...).
INSN_RE='^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]+[[:space:]]+[a-z_]'

# name                 stage  signature regex (grep -E over the disassembly;
#                                        ALL alternatives must each match at
#                                        least once -- see run_one() below)
#                                        -- what each checks for, matching
#                                        the "Targets" column in README.md.
#   01_cs_buffer_add    cs    load,store,fadd   -- two SRV loads + UAV store
#   02_cs_groupshared   cs    lstore,lload,barrier -- threadgroup memory + barrier
#   03_cs_wave          cs    simd,ballot,shuffle   -- SM6 wave ops as AGX SIMD ops
#   04_cs_atomics       cs    atomic             -- device-scope UAV atomics
#   05_vs_passthrough   vs    st_var,ffma        -- UVS output + matrix multiply
#   06_ps_solid         fs    st_tile            -- plain tile-buffer write
#   07_ps_texture       fs    smpf               -- real texture sample instruction
#   08_cs_alu_mix       cs    sinr,log2,while    -- transcendentals + dynamic loop

PASS=0
FAIL=0
TOTAL=0

printf '%-20s %-6s %-6s %8s %7s  %s\n' "SHADER" "STAGE" "RESULT" "BYTES" "INSNS" "NOTES"
printf -- '--------------------------------------------------------------------------------\n'

run_one() {
	name=$1
	stage=$2
	shift 2
	# Remaining args: signature substrings that must each appear somewhere
	# in the disassembly for this to count as a semantic PASS, not just a
	# compile PASS.

	TOTAL=$((TOTAL + 1))

	dxil="$DXIL_DIR/$name.dxil"
	bin="$AGX_DIR/$name.agx.bin"
	disasm="$DISASM_DIR/$name.agx.txt"
	log="$DISASM_DIR/$name.log"

	if [ ! -f "$dxil" ]; then
		printf '%-20s %-6s %-6s %8s %7s  %s\n' "$name" "$stage" "FAIL" "-" "-" "missing $dxil"
		FAIL=$((FAIL + 1))
		return
	fi

	if ! "$DXIL2AGX" -s "$stage" -e main -d "$disasm" --g13x-coherency no "$dxil" "$bin" >"$log" 2>&1; then
		reason=$(grep -m1 "Assertion failed" "$log")
		[ -z "$reason" ] && reason="dxil2agx exited nonzero (see $log)"
		printf '%-20s %-6s %-6s %8s %7s  %s\n' "$name" "$stage" "FAIL" "-" "-" "$reason"
		FAIL=$((FAIL + 1))
		return
	fi

	if [ ! -s "$bin" ] || [ ! -s "$disasm" ]; then
		printf '%-20s %-6s %-6s %8s %7s  %s\n' "$name" "$stage" "FAIL" "-" "-" "empty binary/disassembly"
		FAIL=$((FAIL + 1))
		return
	fi

	bytes=$(wc -c <"$bin" | tr -d ' ')
	insns=$(grep -Ec "$INSN_RE" "$disasm")

	if [ "$insns" -lt 1 ]; then
		printf '%-20s %-6s %-6s %8s %7s  %s\n' "$name" "$stage" "FAIL" "$bytes" "$insns" "no recognizable AGX instructions"
		FAIL=$((FAIL + 1))
		return
	fi

	missing=""
	for sig in "$@"; do
		if ! grep -Eq "$sig" "$disasm"; then
			missing="$missing $sig"
		fi
	done

	if [ -n "$missing" ]; then
		printf '%-20s %-6s %-6s %8s %7s  %s\n' "$name" "$stage" "FAIL" "$bytes" "$insns" "compiled, but missing expected:$missing"
		FAIL=$((FAIL + 1))
		return
	fi

	printf '%-20s %-6s %-6s %8s %7s  %s\n' "$name" "$stage" "PASS" "$bytes" "$insns" "ok"
	PASS=$((PASS + 1))
}

run_one 01_cs_buffer_add  cs "\bload\b" "\bfadd\b" "\bstore\b"
run_one 02_cs_groupshared cs "\blstore\b" "\blload\b" "\bbarrier\b"
run_one 03_cs_wave        cs "\bsimd\b" "\bballot\b" "\bshuffle\b"
run_one 04_cs_atomics     cs "\batomic\b"
run_one 05_vs_passthrough vs "\bst_var\b" "\bffma\b"
run_one 06_ps_solid       fs "\bst_tile\b"
run_one 07_ps_texture     fs "\bsmpf\b"
run_one 08_cs_alu_mix     cs "\bsinr\b" "\blog2\b" "\bwhile\b"

printf -- '--------------------------------------------------------------------------------\n'
echo "dxil-corpus: $PASS/$TOTAL passed"

if [ "$FAIL" -gt 0 ]; then
	exit 1
fi
exit 0
