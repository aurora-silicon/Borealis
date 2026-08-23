/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "hk_aurora_scanout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void
check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

int
main(void)
{
    uint32_t stride = 0;

    check(hk_aurora_tight_linear_stride(3024, 4, 12096, &stride),
          "native J414s BGRA pitch accepted");
    check(stride == 12096,
          "VkSubresourceLayout rowPitch source is exactly 12096");
    check(!hk_aurora_tight_linear_stride(3024, 4, 12160, &stride),
          "ordinary AIL cacheline pitch rejected as non-tight");
    check(!hk_aurora_tight_linear_stride(3023, 4, 12092, &stride),
          "non-16-byte pitch rejected");
    check(!hk_aurora_tight_linear_stride(3024, 4, 12096, NULL),
          "missing output rejected");
    check(!hk_aurora_tight_linear_stride(UINT32_MAX, 4,
                                         UINT64_C(17179869180), &stride),
          "pitch wider than AIL field rejected");

    puts("HkAuroraScanoutTests: all tests passed");
    return 0;
}
