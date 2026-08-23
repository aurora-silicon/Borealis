/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleDapfCore.h"

#include <string.h>

uint64_t ntasi_dapf_entry_offset(uint32_t index)
{
    return (uint64_t)NTASI_DAPF_ENTRY_STRIDE * (uint64_t)index;
}

uint32_t ntasi_dapf_r0_value(uint8_t r0_hi, uint8_t r0_lo)
{
    /* dapf.c:39,80: (config[i].r0_hi << 4) | config[i].r0_lo */
    return ((uint32_t)r0_hi << 4) | (uint32_t)r0_lo;
}

enum ntasi_dapf_status ntasi_dapf_t8020_config_count(uint32_t prop_length, size_t *count)
{
    if (count == NULL)
        return NTASI_DAPF_ERR_ARGUMENT;
    /* dapf.c:28: `!config || !length || (length % sizeof(*config)) != 0` */
    if (prop_length == 0)
        return NTASI_DAPF_ERR_EMPTY;
    if ((prop_length % (uint32_t)sizeof(struct ntasi_dapf_t8020_config)) != 0)
        return NTASI_DAPF_ERR_LENGTH;
    *count = (size_t)(prop_length / (uint32_t)sizeof(struct ntasi_dapf_t8020_config));
    return NTASI_DAPF_OK;
}

enum ntasi_dapf_status ntasi_dapf_t8110_config_count(uint32_t prop_length, size_t *count)
{
    if (count == NULL)
        return NTASI_DAPF_ERR_ARGUMENT;
    /* dapf.c:64: `!config || !length` */
    if (prop_length == 0)
        return NTASI_DAPF_ERR_EMPTY;
    /* dapf.c:69: `length % sizeof(*config) != 0` (a separate check in m1n1,
     * with its own distinct log message). */
    if ((prop_length % (uint32_t)sizeof(struct ntasi_dapf_t8110_config)) != 0)
        return NTASI_DAPF_ERR_LENGTH;
    *count = (size_t)(prop_length / (uint32_t)sizeof(struct ntasi_dapf_t8110_config));
    return NTASI_DAPF_OK;
}

enum ntasi_dapf_generation ntasi_dapf_generation_from_compatible(const char *compatible)
{
    if (compatible == NULL)
        return NTASI_DAPF_GEN_UNKNOWN;
    if (strcmp(compatible, "dart,t8020") == 0) /* dapf.c:109 */
        return NTASI_DAPF_GEN_T8020;
    if (strcmp(compatible, "dart,t6000") == 0) /* dapf.c:111 */
        return NTASI_DAPF_GEN_T6000;
    if (strcmp(compatible, "dart,t8110") == 0) /* dapf.c:113 */
        return NTASI_DAPF_GEN_T8110;
    return NTASI_DAPF_GEN_UNKNOWN; /* dapf.c:115-117 */
}

int ntasi_dapf_generation_uses_t8020_layout(enum ntasi_dapf_generation gen)
{
    /* dapf.c:109-112: both T8020 and T6000 dispatch to dapf_init_t8020(). */
    return gen == NTASI_DAPF_GEN_T8020 || gen == NTASI_DAPF_GEN_T6000;
}

/* dapf.c:134-137. */
const struct ntasi_dapf_known_entry ntasi_dapf_known_entries[] = {
    {"/arm-io/dart-aop", 1},
    {"/arm-io/dart-mtp", 1},
    {"/arm-io/dart-pmp", 1},
    {"/arm-io/dart-isp", 5},
    {"/arm-io/dart-isp0", 5},
    {NULL, -1},
};

const size_t ntasi_dapf_known_entry_count =
    (sizeof(ntasi_dapf_known_entries) / sizeof(ntasi_dapf_known_entries[0])) - 1;

int ntasi_dapf_reg_index_for_path(const char *path)
{
    const struct ntasi_dapf_known_entry *entry;

    if (path == NULL)
        return -1;

    for (entry = ntasi_dapf_known_entries; entry->path != NULL; entry++) {
        if (strcmp(entry->path, path) == 0)
            return entry->reg_index;
    }
    return -1;
}
