/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Overflow-checked private-object size arithmetic.  See aurora_umd_objsize.h.
 */

#include "aurora_umd_objsize.h"

/* The DDI caps a texture at 2048 array slices and 32-bit dimensions, so a
 * subresource count above this is a malformed descriptor, not a large one. */
#define AURORA_UMD_SUBRESOURCE_MAX (32u * 2048u)

bool
aurora_umd_size_add(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b)
        return false;
    if (out != NULL)
        *out = a + b;
    return true;
}

bool
aurora_umd_size_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0u && b > UINT64_MAX / a)
        return false;
    if (out != NULL)
        *out = a * b;
    return true;
}

uint64_t
aurora_umd_size_align(uint64_t value)
{
    uint64_t rounded;

    if (value > AURORA_UMD_PRIVATE_SIZE_MAX)
        return AURORA_UMD_SIZE_INVALID;

    if (!aurora_umd_size_add(value, AURORA_UMD_PRIVATE_ALIGN - 1u, &rounded))
        return AURORA_UMD_SIZE_INVALID;

    rounded &= ~(uint64_t)(AURORA_UMD_PRIVATE_ALIGN - 1u);
    if (rounded > AURORA_UMD_PRIVATE_SIZE_MAX)
        return AURORA_UMD_SIZE_INVALID;

    return rounded;
}

uint64_t
aurora_umd_private_size(uint64_t base, uint64_t count, uint64_t element)
{
    uint64_t array_bytes;
    uint64_t total;

    if (!aurora_umd_size_mul(count, element, &array_bytes))
        return AURORA_UMD_SIZE_INVALID;
    if (!aurora_umd_size_add(base, array_bytes, &total))
        return AURORA_UMD_SIZE_INVALID;

    return aurora_umd_size_align(total);
}

uint32_t
aurora_umd_subresource_count(uint32_t mip_levels, uint32_t array_size)
{
    uint64_t total;

    if (mip_levels == 0u || array_size == 0u)
        return 0u;

    if (!aurora_umd_size_mul(mip_levels, array_size, &total))
        return 0u;
    if (total > AURORA_UMD_SUBRESOURCE_MAX)
        return 0u;

    return (uint32_t)total;
}
