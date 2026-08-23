/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * REG_MULTI_SZ construction and validation for UMD registration.
 * See aurora_umd_registration.h for why this is not as trivial as it looks.
 */

#include "aurora_umd_registration.h"

#include <string.h>

static size_t
aurora_umd_highest_index(uint32_t mask)
{
    size_t highest = 0;
    size_t i;

    for (i = 0; i < AURORA_UMD_INDEX_COUNT; ++i) {
        if (mask & (1u << i))
            highest = i;
    }
    return highest;
}

size_t
aurora_umd_build_multisz(uint32_t mask,
                         const char *driver_name,
                         char *out,
                         size_t cap)
{
    size_t highest;
    size_t name_len;
    size_t used = 0;
    size_t i;

    if (out == NULL || driver_name == NULL || mask == 0u || cap == 0u)
        return 0;
    /* An index outside KMTUMDVERSION is a caller error, not something to
     * silently drop: the resulting value would register at a position the
     * runtime never queries. */
    if (mask >= (1u << AURORA_UMD_INDEX_COUNT))
        return 0;

    name_len = strlen(driver_name);
    if (name_len == 0u)
        return 0;

    highest = aurora_umd_highest_index(mask);

    for (i = 0; i <= highest; ++i) {
        /* Every slot up to `highest` gets a non-empty name -- the placeholder
         * where the driver is not registered.  A zero-length entry here would
         * terminate the value and hide every later index. */
        size_t len = name_len;

        if (used + len + 1u > cap)
            return 0;
        memcpy(out + used, driver_name, len);
        used += len;
        out[used++] = '\0';
    }

    /* REG_MULTI_SZ terminator: the empty string that ends the run. */
    if (used + 1u > cap)
        return 0;
    out[used++] = '\0';

    return used;
}

size_t
aurora_umd_multisz_count(const char *data, size_t len)
{
    size_t count = 0;
    size_t i = 0;

    if (data == NULL || len < 1u)
        return 0;

    while (i < len) {
        size_t start = i;

        while (i < len && data[i] != '\0')
            ++i;
        if (i >= len)
            return 0;               /* unterminated final string */
        if (i == start)
            return count;           /* empty string: end of the run */
        ++count;
        ++i;
    }

    /* Ran off the end without meeting the terminating empty string. */
    return 0;
}

const char *
aurora_umd_multisz_entry(const char *data, size_t len, size_t index)
{
    size_t seen = 0;
    size_t i = 0;

    if (data == NULL)
        return NULL;

    while (i < len) {
        size_t start = i;

        while (i < len && data[i] != '\0')
            ++i;
        if (i >= len || i == start)
            return NULL;            /* malformed, or ran past the end */
        if (seen == index)
            return data + start;
        ++seen;
        ++i;
    }
    return NULL;
}

bool
aurora_umd_validate_multisz(const char *data,
                            size_t len,
                            uint32_t expect_mask,
                            const char *driver_name)
{
    size_t count;
    size_t highest;
    size_t i;

    if (data == NULL || driver_name == NULL || expect_mask == 0u)
        return false;
    if (expect_mask >= (1u << AURORA_UMD_INDEX_COUNT))
        return false;

    count = aurora_umd_multisz_count(data, len);
    if (count == 0u)
        return false;

    highest = aurora_umd_highest_index(expect_mask);
    if (count <= highest)
        return false;               /* the index we need was truncated away */

    for (i = 0; i < count; ++i) {
        const char *entry = aurora_umd_multisz_entry(data, len, i);

        if (entry == NULL || entry[0] == '\0')
            return false;

        if (expect_mask & (1u << i)) {
            if (strcmp(entry, driver_name) != 0)
                return false;
        }
    }

    /* The value must be exactly as long as its content: trailing bytes after
     * the terminator mean the writer computed a length that disagrees with the
     * encoding, and the registry would keep whatever it was handed. */
    {
        size_t consumed = 0;

        for (i = 0; i < count; ++i) {
            const char *entry = aurora_umd_multisz_entry(data, len, i);

            consumed += strlen(entry) + 1u;
        }
        consumed += 1u;             /* terminating empty string */
        if (consumed != len)
            return false;
    }

    return true;
}
