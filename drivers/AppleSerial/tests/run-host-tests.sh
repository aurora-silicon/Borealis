#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-serial-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    core=$3
    tests=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/$core" \
        "$root/$tests" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" apple-serial-core \
    AppleSerialCore.c tests/AppleSerialCoreTests.c
build_and_run "$compiler" apple-hvxfer-core \
    AppleHvXferCore.c tests/AppleHvXferCoreTests.c

if command -v clang >/dev/null 2>&1; then
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        build_and_run clang apple-serial-core-sanitize \
            AppleSerialCore.c tests/AppleSerialCoreTests.c \
            -fno-omit-frame-pointer -fsanitize=address,undefined
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        build_and_run clang apple-hvxfer-core-sanitize \
            AppleHvXferCore.c tests/AppleHvXferCoreTests.c \
            -fno-omit-frame-pointer -fsanitize=address,undefined
fi

# The IOCTL ABI header is shared with a user-mode client, so it must compile
# standalone with no WDK in the include path -- the AppleSmcGpioIoctl.h /
# AppleAopIoctl.h convention. Compiling it here with no WDK is itself part of
# the contract: a Python or PowerShell client can only be generated from a
# header that stands alone.
#
# It also pins every field offset and every control code, because the only
# other implementation of this ABI is hand-written byte arithmetic in
# ABG file transfer -- there is no shared header to keep the two honest,
# so the numbers that client uses are asserted here instead.
cat > "$out/ioctl-standalone.c" <<'EOF'
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef char     CHAR;
typedef int32_t  INT32;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
#include "AppleHvXferIoctl.h"

static int failures;

#define EXPECT(_expr, _want)                                                  \
    do {                                                                      \
        unsigned long long got_ = (unsigned long long)(_expr);                \
        unsigned long long want_ = (unsigned long long)(_want);               \
        if (got_ != want_) {                                                  \
            printf("apple-hvxfer-ioctl: FAIL: %s = %llu, expected %llu\n",    \
                   #_expr, got_, want_);                                      \
            failures++;                                                       \
        }                                                                     \
    } while (0)

int main(void)
{
    /* Sizes. The COMMAND payload rides immediately after the fixed header, so
     * both headers must stay 8-byte multiples or the payload loses its natural
     * alignment on ARM64. */
    EXPECT(sizeof(APPLE_HVXFER_ATTACH_IN), 24u);
    EXPECT(sizeof(APPLE_HVXFER_INFO), 96u);
    EXPECT(sizeof(APPLE_HVXFER_COMMAND_IN), 88u);
    EXPECT(sizeof(APPLE_HVXFER_COMMAND_OUT), 24u);
    EXPECT(sizeof(APPLE_HVXFER_COMMAND_IN) % 8u, 0u);
    EXPECT(sizeof(APPLE_HVXFER_COMMAND_OUT) % 8u, 0u);

    EXPECT(offsetof(APPLE_HVXFER_ATTACH_IN, Version), 0u);
    EXPECT(offsetof(APPLE_HVXFER_ATTACH_IN, Flags), 4u);
    EXPECT(offsetof(APPLE_HVXFER_ATTACH_IN, DoorbellBase), 8u);
    EXPECT(offsetof(APPLE_HVXFER_ATTACH_IN, WindowSize), 16u);

    EXPECT(offsetof(APPLE_HVXFER_INFO, Version), 0u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, State), 4u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, DoorbellBase), 8u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, Id), 16u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, ProtocolVersion), 20u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, Features), 24u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, PageSize), 28u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, ProbeReason), 32u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, WindowMode), 36u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, WindowPhys), 40u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, WindowSize), 48u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, MaxXfer), 52u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, LastStatus), 56u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, LastResult), 60u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, DeviceSeq), 64u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, DeviceErrors), 68u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, Commands), 72u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, LocalRejects), 76u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, BytesToGuest), 80u);
    EXPECT(offsetof(APPLE_HVXFER_INFO, BytesToHost), 88u);

    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Version), 0u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Command), 4u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Tag), 8u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Offset), 12u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Length), 16u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Flags), 20u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_IN, Name), 24u);

    EXPECT(offsetof(APPLE_HVXFER_COMMAND_OUT, Version), 0u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_OUT, Status), 4u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_OUT, Result), 8u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_OUT, DeviceSeq), 12u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_OUT, DeviceErrors), 16u);
    EXPECT(offsetof(APPLE_HVXFER_COMMAND_OUT, Copied), 20u);

    /* The four control codes, as ABG file transfer computes them. */
    EXPECT(IOCTL_APPLE_HVXFER_ATTACH, 0x22a200u);
    EXPECT(IOCTL_APPLE_HVXFER_DETACH, 0x22a204u);
    EXPECT(IOCTL_APPLE_HVXFER_INFO, 0x226208u);
    EXPECT(IOCTL_APPLE_HVXFER_COMMAND, 0x22a20cu);

    if (failures)
        return 1;
    printf("apple-hvxfer: IOCTL ABI layout passed\n");
    return 0;
}
EOF
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    -I "$root" "$out/ioctl-standalone.c" -o "$out/ioctl-standalone"
"$out/ioctl-standalone"

# m1n1's handle_xfer() refuses any doorbell access that is not 4 or 8 bytes
# wide, and a refused access ends in hv_exc_proxy(EXC_SYNC) -- the guest parks
# in the hypervisor shell and the machine needs a human. The core tests assert
# the sequencer never issues a narrow access; this asserts the KMDF half cannot
# either, by never naming a sub-word register accessor.
if grep -nE 'READ_REGISTER_(UCHAR|USHORT)|WRITE_REGISTER_(UCHAR|USHORT)|(READ|WRITE)_REGISTER_BUFFER' \
        "$root/AppleHvXfer.c"; then
    echo "AppleHvXfer.c: a sub-word doorbell access would fault EL2" >&2
    exit 1
fi

# Cross-repo ABI parity against the m1n1 tree this was written against.
# Skipped, not failed, when that tree is absent, so the drivers repo still
# tests standalone.
m1n1_dir=${M1N1_SOURCE_DIR:-$(CDPATH= cd -- "$root/../.." && pwd)/../m1n1}
if [ -r "$m1n1_dir/src/hv_xfer.h" ]; then
    python3 "$root/tests/check-hvxfer-abi-parity.py" \
        "$root/AppleHvXferCore.h" "$m1n1_dir/src/hv_xfer.h"
else
    echo "AppleSerial: hv_xfer ABI parity SKIPPED (no $m1n1_dir/src/hv_xfer.h)"
fi

echo "AppleSerial: host + ASan/UBSan tests passed"
