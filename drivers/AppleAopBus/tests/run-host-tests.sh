#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# Host tests for the AppleAopBus portable core.  No hardware is touched:
# nothing opens /dev/cu.usbmodem*, no proxy connection is made, and no guest is
# contacted.
#
# There is deliberately NO driver binary in this directory and no .inx.  See
# README.md section 7: the device-model refactor is not landing until the AOP
# has been shown to answer RTKit from Windows at all.  What is here is the part
# of that refactor which is a consequence of the protocol rather than of
# anything hardware might reveal, so it can be proven now.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-aop-bus-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"
compiler=${CC:-cc}

# shellcheck disable=SC2086
"$compiler" $CFLAGS "$root/AppleAopBusCore.c" \
    "$root/tests/AppleAopBusCoreTests.c" -o "$out/aop-bus"
"$out/aop-bus"

if command -v clang >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        clang $CFLAGS -fsanitize=address,undefined "$root/AppleAopBusCore.c" \
            "$root/tests/AppleAopBusCoreTests.c" -o "$out/aop-bus-sanitize"
    "$out/aop-bus-sanitize"
fi

# --- the design's own guard rails ----------------------------------------
# These assert properties of the SIBLING drivers that the refactor depends on
# not silently changing underneath it.

audio_hw="$root/../AppleAopAudio/AppleAopHw.c"
if [ -r "$audio_hw" ]; then
    # The two discard sites are the entire reason this bus exists (README.md
    # section 1).  If someone fixes them in place, the design note is stale and
    # should be revisited rather than left claiming a problem that is gone.
    if ! grep -q 'header.category != NTASI_AOP_EPIC_CATEGORY_REPLY || header.tag != tag' \
        "$audio_hw"; then
        echo "NOTE: AppleAopEpicCall's discard site has changed shape." >&2
        echo "      AppleAopBus/README.md section 1 cites it by line; re-read" >&2
        echo "      it before trusting the design rationale." >&2
        exit 1
    fi
    if ! grep -q 'ntasi_aop_service_is_audio' "$audio_hw"; then
        echo "NOTE: AppleAopFindAudioService's filter has changed shape." >&2
        echo "      AppleAopBus/README.md section 1 cites it; re-read it." >&2
        exit 1
    fi
fi

# The mutual exclusion is the premise of the whole design.  If a third driver
# starts binding an AOP ACPI ID, this needs revisiting.
aop_ids=$(grep -l 'ACPI\\NTAS008[12]' "$root"/../*/*.inx 2>/dev/null | wc -l | tr -d ' ')
if [ "$aop_ids" != "2" ]; then
    echo "NOTE: expected exactly 2 drivers binding an AOP ACPI ID (NTAS0081," >&2
    echo "      NTAS0082); found $aop_ids. AppleAopBus/README.md assumes two." >&2
    exit 1
fi

echo "AppleAopBus: host + ASan/UBSan tests passed"
