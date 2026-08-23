/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Host tests for the private-object size arithmetic.
 *
 * These are the calculations whose overflow becomes a heap buffer overflow
 * inside the D3D runtime (see aurora_umd_objsize.h), so the tests are written
 * around the boundary values rather than the happy path.
 */

#include "aurora_umd_objsize.h"

#include <stdio.h>
#include <stdlib.h>

static void
check(int condition, const char *what)
{
    if (!condition) {
        printf("FAIL: %s\n", what);
        exit(1);
    }
}

static void
test_checked_add(void)
{
    uint64_t out = 0;

    check(aurora_umd_size_add(1u, 2u, &out) && out == 3u, "1 + 2");
    check(aurora_umd_size_add(UINT64_MAX, 0u, &out) && out == UINT64_MAX,
          "max + 0");
    check(!aurora_umd_size_add(UINT64_MAX, 1u, NULL), "max + 1 overflows");
    check(!aurora_umd_size_add(UINT64_MAX / 2u + 1u, UINT64_MAX / 2u + 1u, NULL),
          "half+1 doubled overflows");

    printf("aurora-umd-objsize-add: OK\n");
}

static void
test_checked_mul(void)
{
    uint64_t out = 0;

    check(aurora_umd_size_mul(0u, UINT64_MAX, &out) && out == 0u,
          "0 * max is 0");
    check(aurora_umd_size_mul(6u, 7u, &out) && out == 42u, "6 * 7");
    check(aurora_umd_size_mul(UINT64_MAX, 1u, &out) && out == UINT64_MAX,
          "max * 1");
    check(!aurora_umd_size_mul(UINT64_MAX, 2u, NULL), "max * 2 overflows");
    check(!aurora_umd_size_mul(1ull << 32, 1ull << 32, NULL),
          "2^32 squared overflows");
    check(aurora_umd_size_mul((1ull << 32) - 1u, (1ull << 32) - 1u, &out),
          "(2^32-1) squared is representable");

    printf("aurora-umd-objsize-mul: OK\n");
}

static void
test_alignment(void)
{
    check(aurora_umd_size_align(0u) == 0u, "0 aligns to 0");
    check(aurora_umd_size_align(1u) == AURORA_UMD_PRIVATE_ALIGN,
          "1 aligns up to the alignment");
    check(aurora_umd_size_align(AURORA_UMD_PRIVATE_ALIGN) ==
              AURORA_UMD_PRIVATE_ALIGN,
          "an aligned value is unchanged");
    check(aurora_umd_size_align(AURORA_UMD_PRIVATE_ALIGN + 1u) ==
              2u * AURORA_UMD_PRIVATE_ALIGN,
          "align+1 rounds to the next multiple");
    check((aurora_umd_size_align(1234u) % AURORA_UMD_PRIVATE_ALIGN) == 0u,
          "every aligned result is a multiple of the alignment");

    /* The ceiling exists so a nonsense descriptor is rejected by arithmetic
     * rather than by the allocator. */
    check(aurora_umd_size_align(AURORA_UMD_PRIVATE_SIZE_MAX) ==
              AURORA_UMD_PRIVATE_SIZE_MAX,
          "the ceiling itself is representable");
    check(aurora_umd_size_align(AURORA_UMD_PRIVATE_SIZE_MAX + 1u) ==
              AURORA_UMD_SIZE_INVALID,
          "one byte past the ceiling is rejected");
    check(aurora_umd_size_align(UINT64_MAX) == AURORA_UMD_SIZE_INVALID,
          "max is rejected rather than wrapped to 0");

    printf("aurora-umd-objsize-align: OK\n");
}

static void
test_private_size(void)
{
    /* The shape every pfnCalcPrivate*Size uses: a fixed header plus a
     * per-subresource or per-slot array. */
    check(aurora_umd_private_size(64u, 0u, 8u) == 64u,
          "header only, already aligned");
    check(aurora_umd_private_size(64u, 4u, 8u) == 96u,
          "header plus four 8-byte slots");
    check(aurora_umd_private_size(65u, 0u, 0u) == 80u,
          "an unaligned header is rounded up");

    /* The failure that matters: count * element wrapping to something small. */
    check(aurora_umd_private_size(64u, UINT64_MAX, 2u) ==
              AURORA_UMD_SIZE_INVALID,
          "a wrapping element array is rejected");
    check(aurora_umd_private_size(UINT64_MAX, 1u, 1u) ==
              AURORA_UMD_SIZE_INVALID,
          "a wrapping header addition is rejected");
    check(aurora_umd_private_size(1u, 1ull << 32, 1ull << 32) ==
              AURORA_UMD_SIZE_INVALID,
          "2^32 slots of 2^32 bytes is rejected");
    /* Representable arithmetic that is still absurd must also be refused. */
    check(aurora_umd_private_size(0u, 1024u, 1024u * 1024u) ==
              AURORA_UMD_SIZE_INVALID,
          "1 GiB of private storage exceeds the ceiling");

    printf("aurora-umd-objsize-private: OK\n");
}

static void
test_subresource_count(void)
{
    check(aurora_umd_subresource_count(1u, 1u) == 1u, "1 mip, 1 slice");
    check(aurora_umd_subresource_count(12u, 1u) == 12u, "12 mips, 1 slice");
    check(aurora_umd_subresource_count(10u, 6u) == 60u, "cube with 10 mips");
    check(aurora_umd_subresource_count(32u, 2048u) == 65536u,
          "the D3D11 maximum is accepted");

    check(aurora_umd_subresource_count(0u, 4u) == 0u, "zero mips is refused");
    check(aurora_umd_subresource_count(4u, 0u) == 0u, "zero slices is refused");
    check(aurora_umd_subresource_count(33u, 2048u) == 0u,
          "one past the maximum is refused");
    check(aurora_umd_subresource_count(0xffffffffu, 0xffffffffu) == 0u,
          "a wrapping product is refused, not wrapped");

    printf("aurora-umd-objsize-subresources: OK\n");
}

int
main(void)
{
    test_checked_add();
    test_checked_mul();
    test_alignment();
    test_private_size();
    test_subresource_count();
    return 0;
}
