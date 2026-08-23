#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# Host tests for the AppleLidAngle portable cores.  No hardware is touched:
# nothing opens /dev/cu.usbmodem*, no proxy connection is made, and no guest is
# contacted.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-lid-angle-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$@" "$root/tests/$test_source" -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}

build_and_run "$compiler" lid-angle-core AppleLidAngleCoreTests.c \
    "$root/AppleLidAngleCore.c"
build_and_run "$compiler" lid-angle-hid AppleLidAngleHidCoreTests.c \
    "$root/AppleLidAngleCore.c" "$root/AppleLidAngleHidCore.c"
build_and_run "$compiler" lid-angle-telemetry AppleLidAngleTelemetryTests.c

if command -v clang >/dev/null 2>&1; then
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        build_and_run clang lid-angle-core-sanitize AppleLidAngleCoreTests.c \
            "$root/AppleLidAngleCore.c" -fsanitize=address,undefined
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        build_and_run clang lid-angle-hid-sanitize AppleLidAngleHidCoreTests.c \
            "$root/AppleLidAngleCore.c" "$root/AppleLidAngleHidCore.c" \
            -fsanitize=address,undefined
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        build_and_run clang lid-angle-telemetry-sanitize \
            AppleLidAngleTelemetryTests.c -fsanitize=address,undefined
fi

# --- source guards -------------------------------------------------------
# AppleLidAngleHw.c cannot be compiled on the host (it is WDK/MMIO glue), so
# the properties below are asserted against its text instead.  Each failure
# message states the machine-level consequence, not the rule.

hw="$root/AppleLidAngleHw.c"
[ -r "$hw" ] || { echo "FAIL: AppleLidAngleHw.c is missing" >&2; exit 1; }

# The AOP is the system's always-on sensor hub and this driver is a passive
# reader of one of its services.  Halting the coprocessor on D0 exit would take
# the microphone array and the ambient light sensor down with it.
if grep -q 'CPU_RUN[^)]*)\s*&\s*~\|~NTASI_AOP_CPU_RUN' "$hw"; then
    echo "FAIL: AppleLidAngleHw.c clears CPU_RUN. Halting the AOP would also" >&2
    echo "      stop the microphone array and the ambient light sensor." >&2
    exit 1
fi

# Every EPIC service must be matched by its announced name.  m1n1's own two
# endpoint tables disagree about whether 0x24 is ALS or LAS
# (fw/aop/client.py:13 vs hv/trace_aop.py:231), which is exactly why aop.rs
# scans 0x20..0x2e and keys off the string.
if ! grep -q 'ntasi_las_service_name_matches' "$hw"; then
    echo "FAIL: AppleLidAngleHw.c does not match the service by name. m1n1's" >&2
    echo "      two endpoint tables disagree about endpoint 0x24, so a" >&2
    echo "      hardcoded endpoint number would bind the wrong sensor." >&2
    exit 1
fi
if grep -qE '(endpoint|Endpoint)[A-Za-z]* *(==|=) *0x2[0-9a-eA-E]\b' "$hw"; then
    echo "FAIL: AppleLidAngleHw.c compares an endpoint against a literal AFK" >&2
    echo "      endpoint number. The las endpoint is a firmware property." >&2
    exit 1
fi

# The telemetry must land in the driver software key.  A device-key write has
# been silently lost in this tree before (AppleDisplay).
if ! grep -q 'PLUGPLAY_REGKEY_DRIVER' "$root/AppleLidAngle.c"; then
    echo "FAIL: AppleLidAngle.c does not open PLUGPLAY_REGKEY_DRIVER. Start" >&2
    echo "      telemetry written to the device key has been silently lost" >&2
    echo "      in this tree before." >&2
    exit 1
fi
# Matched with the trailing comma so the identifier only trips this when it is
# actually passed as an argument; the file names it in prose to explain why it
# is not used, and that explanation must not fail its own guard.
if grep -q 'PLUGPLAY_REGKEY_DEVICE,' "$root/AppleLidAngle.c"; then
    echo "FAIL: AppleLidAngle.c passes PLUGPLAY_REGKEY_DEVICE to a registry" >&2
    echo "      open. Device-key telemetry has been silently lost here before." >&2
    exit 1
fi

# --- the sidecar layout must describe the real record ---------------------
# The .layout.json is what an offline decoder is generated from. If it drifts
# from the header, a decoder reads the right bytes under the wrong names and
# nobody finds out.
if command -v python3 >/dev/null 2>&1; then
    AURORA_LAS_ROOT="$root" python3 - <<'PY'
import json, os, re, sys

root = os.environ["AURORA_LAS_ROOT"]
layout = json.load(open(os.path.join(root, "AppleLidAngleTelemetry.layout.json")))
header = open(os.path.join(root, "AppleLidAngleTelemetry.h")).read()

fail = []

# 1. The declared field table must tile the record with no holes.
cursor = 0
for field in layout["fields"]:
    if field["offset"] != cursor:
        fail.append("layout field %s claims offset %d, the table implies %d"
                    % (field["name"], field["offset"], cursor))
    cursor += field["size"]
if cursor != layout["size"]:
    fail.append("layout fields sum to %d, size says %d" % (cursor, layout["size"]))

# 2. Every offset the header asserts must match the layout.
asserted = dict((m[0], int(m[1]))
                for m in re.findall(
                    r"APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET\((\w+),\s*(\d+)u\)",
                    header))
declared = dict((f["name"], f["offset"]) for f in layout["fields"])
if asserted != declared:
    for name in sorted(set(asserted) | set(declared)):
        if asserted.get(name) != declared.get(name):
            fail.append("offset disagreement for %s: header %r, layout %r"
                        % (name, asserted.get(name), declared.get(name)))

# 3. The header's _Static_assert size must match.
size = re.search(r"sizeof\(struct apple_lid_angle_start_telemetry_v1\) == (\d+)u",
                 header)
if not size or int(size.group(1)) != layout["size"]:
    fail.append("header size assert %s, layout size %d"
                % (size and size.group(1), layout["size"]))

# 4. The magic constants must agree, including their ASCII spelling.
for key, macro in (("signature", "APPLE_LID_ANGLE_TELEMETRY_SIGNATURE"),
                   ("success_marker", "APPLE_LID_ANGLE_TELEMETRY_SUCCESS_MARKER")):
    m = re.search(macro + r"\s+UINT32_C\((0x[0-9a-fA-F]+)\)", header)
    if not m:
        fail.append("cannot find %s in the header" % macro)
        continue
    value = int(m.group(1), 16)
    if value != layout[key]["value"]:
        fail.append("%s: header %d, layout %d" % (macro, value, layout[key]["value"]))
    text = value.to_bytes(4, "little").decode("ascii")
    if text != layout[key]["ascii"]:
        fail.append("%s decodes to %r, layout says %r"
                    % (macro, text, layout[key]["ascii"]))

# 5. The value name and the driver key must match the header.
m = re.search(r'APPLE_LID_ANGLE_TELEMETRY_VALUE\s+L"([^"]+)"', header)
if not m or m.group(1) != layout["registry"]["value"]:
    fail.append("registry value name disagreement")
if layout["registry"]["plugplay_key"] != "PLUGPLAY_REGKEY_DRIVER":
    fail.append("the layout does not name the driver software key")

if fail:
    sys.stderr.write("FAIL: AppleLidAngleTelemetry.layout.json has drifted from\n"
                     "      AppleLidAngleTelemetry.h. An offline decoder built\n"
                     "      from it would read the right bytes under the wrong\n"
                     "      names:\n")
    for line in fail:
        sys.stderr.write("        - %s\n" % line)
    raise SystemExit(1)
print("AppleLidAngleTelemetry.layout.json: matches the header (%d fields, %d bytes)"
      % (len(layout["fields"]), layout["size"]))
PY
else
    printf 'AppleLidAngle: SKIP layout cross-check (no python3)\n'
fi

echo "AppleLidAngle: host + ASan/UBSan tests passed"
