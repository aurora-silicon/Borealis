/* SPDX-License-Identifier: MIT */
#include "agxw_cdd_copy.h"

#include <limits.h>

int agxw_cdd_linear_plan(uint64_t byte_count,
                         struct agxw_cdd_linear_plan *plan)
{
    return agxw_cdd_linear_plan_offsets(byte_count, 0u, 0u, plan);
}

int agxw_cdd_linear_plan_offsets(uint64_t byte_count,
                                 size_t source_page_offset,
                                 size_t destination_page_offset,
                                 struct agxw_cdd_linear_plan *plan)
{
    uint64_t remaining;
    uint32_t batches = 0u;

    if (plan == NULL || byte_count == 0u ||
        byte_count > AGXW_CDD_COPY_MAX_BYTES ||
        source_page_offset >= 4096u || destination_page_offset >= 4096u)
        return -1;
    remaining = byte_count;
    while (remaining != 0u) {
        size_t chunk = agxw_cdd_batch_chunk(
            remaining > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)remaining,
            source_page_offset, destination_page_offset);

        if (chunk == 0u || ++batches > AGXW_CDD_COPY_MAX_BATCHES)
            return -1;
        remaining -= (uint64_t)chunk;
        source_page_offset =
            (source_page_offset + chunk) & (size_t)4095u;
        destination_page_offset =
            (destination_page_offset + chunk) & (size_t)4095u;
    }
    plan->byte_count = byte_count;
    plan->batch_count = batches;
    /* One source and one destination reserved mapping per batch. */
    plan->mapping_count = batches * 2u;
    return 0;
}

size_t agxw_cdd_batch_chunk(size_t remaining,
                            size_t source_page_offset,
                            size_t destination_page_offset)
{
    size_t limit = (size_t)AGXW_CDD_COPY_BATCH_BYTES;

    if (remaining == 0u || source_page_offset >= 4096u ||
        destination_page_offset >= 4096u)
        return 0u;
    if (limit > source_page_offset)
        limit -= source_page_offset;
    else
        return 0u;
    if ((size_t)AGXW_CDD_COPY_BATCH_BYTES - destination_page_offset < limit)
        limit = (size_t)AGXW_CDD_COPY_BATCH_BYTES -
                destination_page_offset;
    return remaining < limit ? remaining : limit;
}

int agxw_cdd_row_map_count_add(uint64_t rows, uint64_t bytes_per_row,
                               uint32_t mappings_per_span,
                               uint32_t *mapping_count)
{
    uint64_t spans;
    uint64_t added;
    uint64_t total;

    if (mapping_count == NULL || rows == 0u || bytes_per_row == 0u ||
        mappings_per_span == 0u)
        return -1;
    spans = (bytes_per_row + 16384u - 1u) / 16384u;
    if (spans > UINT64_MAX / rows)
        return -1;
    added = spans * rows;
    if (added > UINT64_MAX / mappings_per_span)
        return -1;
    added *= mappings_per_span;
    total = (uint64_t)*mapping_count + added;
    if (total > AGXW_CDD_COPY_MAX_ROW_MAPS || total > UINT32_MAX)
        return -1;
    *mapping_count = (uint32_t)total;
    return 0;
}

enum agxw_cdd_content_authority agxw_cdd_choose_content_authority(
    int alias_has_content, int gpu_has_content)
{
    if (alias_has_content)
        return AGXW_CDD_AUTHORITY_ALIAS;
    if (gpu_has_content)
        return AGXW_CDD_AUTHORITY_GPU;
    return AGXW_CDD_AUTHORITY_PRESERVE;
}

int agxw_cdd_qpc_budget_expired(uint64_t start, uint64_t now,
                                uint64_t frequency,
                                uint32_t budget_us)
{
    uint64_t seconds;
    uint64_t remainder;
    uint64_t frequency_seconds;
    uint64_t frequency_fraction;
    uint64_t fractional_ticks;
    uint64_t budget_ticks;

    if (now < start || frequency == 0u || budget_us == 0u)
        return 1;
    seconds = (uint64_t)budget_us / UINT64_C(1000000);
    remainder = (uint64_t)budget_us % UINT64_C(1000000);
    if (seconds != 0u && frequency > UINT64_MAX / seconds)
        return 1;
    budget_ticks = frequency * seconds;
    frequency_seconds = frequency / UINT64_C(1000000);
    frequency_fraction = frequency % UINT64_C(1000000);
    if (remainder != 0u &&
        frequency_seconds > UINT64_MAX / remainder)
        return 1;
    fractional_ticks = frequency_seconds * remainder;
    /* Both factors below are < 1,000,000, so the rounded remainder cannot
     * overflow. */
    fractional_ticks +=
        (frequency_fraction * remainder + UINT64_C(999999)) /
        UINT64_C(1000000);
    if (budget_ticks > UINT64_MAX - fractional_ticks)
        return 1;
    budget_ticks += fractional_ticks;
    return now - start >= budget_ticks;
}
