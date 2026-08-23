/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Host tests for UMD registration payload construction.
 *
 * The failure this guards against is invisible: a REG_MULTI_SZ that looks
 * right in regedit but terminates early, so dxgkrnl never finds the driver at
 * the index the runtime asks for, and nothing anywhere reports an error.
 */

#include "aurora_umd_registration.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
check(int condition, const char *what)
{
    if (!condition) {
        printf("FAIL: %s\n", what);
        exit(1);
    }
}

#define DRIVER "AuroraD3D10.dll"

static void
test_build_shape(void)
{
    char buf[AURORA_UMD_MULTISZ_MAX];
    size_t len;

    memset(buf, 0x7f, sizeof buf);
    len = aurora_umd_build_multisz(AURORA_UMD_REGISTERED_INDEX_MASK, DRIVER,
                                   buf, sizeof buf);
    check(len > 0, "the registered mask builds");

    /* DX10 (1) and DX11 (2) are registered, so DX9 (0) must still be occupied
     * or the value truncates.  Three entries, not two. */
    check(aurora_umd_multisz_count(buf, len) == 3,
          "three entries: DX9 placeholder, DX10, DX11");

    check(strcmp(aurora_umd_multisz_entry(buf, len, 0), DRIVER) == 0,
          "index 0 is occupied");
    check(strcmp(aurora_umd_multisz_entry(buf, len, AURORA_UMD_INDEX_DX10),
                 DRIVER) == 0,
          "index 1 (DX10) names the driver");
    check(strcmp(aurora_umd_multisz_entry(buf, len, AURORA_UMD_INDEX_DX11),
                 DRIVER) == 0,
          "index 2 (DX11) names the driver");
    check(aurora_umd_multisz_entry(buf, len, AURORA_UMD_INDEX_DX12) == NULL,
          "index 3 (DX12) is absent -- no D3D12 UMD exists");

    /* Encoding: run of NUL-terminated strings ended by an empty string. */
    check(buf[len - 1] == '\0' && buf[len - 2] == '\0',
          "the value ends in a double NUL");
    check(len == 3u * (strlen(DRIVER) + 1u) + 1u,
          "length is exactly three names plus the terminator");

    printf("aurora-umd-registration-build: OK\n");
}

/* The whole point of this module.  A zero-length entry anywhere terminates the
 * value, so "skip DX9" is not expressible and must not be silently produced. */
static void
test_no_truncating_empty_entry(void)
{
    char buf[AURORA_UMD_MULTISZ_MAX];
    size_t len;
    size_t i;

    len = aurora_umd_build_multisz(AURORA_UMD_REGISTERED_INDEX_MASK, DRIVER,
                                   buf, sizeof buf);
    check(len > 0, "builds");

    /* No empty entry before the terminator. */
    for (i = 0; i + 2 < len; ++i) {
        check(!(buf[i] == '\0' && buf[i + 1] == '\0'),
              "no double NUL before the end");
    }

    /* And the hand-written mistake this replaces is rejected on sight. */
    {
        static const char skipped_dx9[] = "\0" "AuroraD3D10.dll\0" "\0";

        check(!aurora_umd_validate_multisz(skipped_dx9, sizeof skipped_dx9 - 1,
                                           AURORA_UMD_REGISTERED_INDEX_MASK,
                                           DRIVER),
              "a leading empty entry is rejected");
    }

    printf("aurora-umd-registration-truncation: OK\n");
}

static void
test_validate_round_trip(void)
{
    char buf[AURORA_UMD_MULTISZ_MAX];
    size_t len;

    len = aurora_umd_build_multisz(AURORA_UMD_REGISTERED_INDEX_MASK, DRIVER,
                                   buf, sizeof buf);
    check(aurora_umd_validate_multisz(buf, len,
                                      AURORA_UMD_REGISTERED_INDEX_MASK, DRIVER),
          "what we build, we accept");

    /* A value that registers only DX10 must not satisfy a DX10|DX11
     * expectation -- that is exactly the regression that would quietly undo
     * the two-index decision. */
    {
        static const char dx10_only[] = "AuroraD3D10.dll\0" "AuroraD3D10.dll\0" "\0";

        check(aurora_umd_validate_multisz(dx10_only, sizeof dx10_only - 1,
                                          1u << AURORA_UMD_INDEX_DX10, DRIVER),
              "a DX10-only value satisfies a DX10-only expectation");
        check(!aurora_umd_validate_multisz(dx10_only, sizeof dx10_only - 1,
                                           AURORA_UMD_REGISTERED_INDEX_MASK,
                                           DRIVER),
              "but not a DX10|DX11 expectation -- index 2 is missing");
    }

    /* Wrong file name at a registered index. */
    {
        static const char wrong[] = "a.dll\0" "b.dll\0" "c.dll\0" "\0";

        check(!aurora_umd_validate_multisz(wrong, sizeof wrong - 1,
                                           AURORA_UMD_REGISTERED_INDEX_MASK,
                                           DRIVER),
              "a value naming another driver is rejected");
    }

    /* Missing terminator. */
    {
        static const char unterminated[] = "AuroraD3D10.dll";

        check(!aurora_umd_validate_multisz(unterminated,
                                           sizeof unterminated - 1,
                                           1u << AURORA_UMD_INDEX_DX9, DRIVER),
              "an unterminated value is rejected");
    }

    printf("aurora-umd-registration-validate: OK\n");
}

static void
test_bad_arguments_fail_closed(void)
{
    char buf[AURORA_UMD_MULTISZ_MAX];
    char tiny[4];

    check(aurora_umd_build_multisz(0u, DRIVER, buf, sizeof buf) == 0,
          "an empty mask builds nothing");
    check(aurora_umd_build_multisz(1u << 8, DRIVER, buf, sizeof buf) == 0,
          "an index outside KMTUMDVERSION is refused");
    check(aurora_umd_build_multisz(AURORA_UMD_REGISTERED_INDEX_MASK, "",
                                   buf, sizeof buf) == 0,
          "an empty driver name is refused");
    check(aurora_umd_build_multisz(AURORA_UMD_REGISTERED_INDEX_MASK, DRIVER,
                                   NULL, 16) == 0,
          "a null buffer is refused");

    /* Truncation must produce nothing, never a partial value: a half-written
     * REG_MULTI_SZ is exactly the invisible failure this module exists for. */
    check(aurora_umd_build_multisz(AURORA_UMD_REGISTERED_INDEX_MASK, DRIVER,
                                   tiny, sizeof tiny) == 0,
          "an undersized buffer yields nothing rather than a partial value");

    printf("aurora-umd-registration-args: OK\n");
}

/* The mask must stay in step with the miniport's AGXW_UMD_REGISTERED_INDEX_MASK
 * (drivers/AppleAgxWddm/core/agxw_contract.h).  That header is WDK-free by
 * design, so the value is checked here rather than only at the Windows
 * boundary -- the two drivers are built separately and would otherwise drift
 * without anything failing until an install did not bind. */
static void
test_mask_matches_contract(void)
{
    check(AURORA_UMD_INDEX_DX9 == 0 && AURORA_UMD_INDEX_DX10 == 1 &&
              AURORA_UMD_INDEX_DX11 == 2 && AURORA_UMD_INDEX_DX12 == 3,
          "index numbering matches KMTUMDVERSION");
    check(AURORA_UMD_REGISTERED_INDEX_MASK == 0x6u,
          "registered mask is DX10|DX11 == 0x6");
    printf("aurora-umd-registration-contract: OK\n");
}

int
main(void)
{
    test_build_shape();
    test_no_truncating_empty_entry();
    test_validate_round_trip();
    test_bad_arguments_fail_closed();
    test_mask_matches_contract();
    return 0;
}
