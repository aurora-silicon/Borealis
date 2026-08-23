/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_backing_pool.h"

static void agxw_backing_pool_copy(void *destination, const void *source,
                                   size_t size)
{
    uint8_t *out = (uint8_t *)destination;
    const uint8_t *in = (const uint8_t *)source;
    size_t index;

    for (index = 0u; index < size; index++)
        out[index] = in[index];
}

static int agxw_backing_pool_add(uint64_t base, uint64_t size,
                                 uint64_t *end)
{
    if (size == 0u || base > UINT64_MAX - size)
        return 0;
    *end = base + size;
    return 1;
}

static int agxw_backing_pool_optional_range_valid(
    uint64_t base, uint64_t size, uint64_t minimum, uint64_t maximum)
{
    uint64_t end;

    if (size == 0u)
        return base == 0u;
    return (base & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) == 0u &&
           (size & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) == 0u &&
           agxw_backing_pool_add(base, size, &end) &&
           base >= minimum && end <= maximum;
}

static int agxw_backing_pool_ranges_overlap(
    uint64_t first_base, uint64_t first_size,
    uint64_t second_base, uint64_t second_size)
{
    uint64_t first_end;
    uint64_t second_end;

    if (first_size == 0u || second_size == 0u ||
        !agxw_backing_pool_add(first_base, first_size, &first_end) ||
        !agxw_backing_pool_add(second_base, second_size, &second_end))
        return 0;
    return first_base < second_end && second_base < first_end;
}

uint32_t agxw_backing_pool_crc32(const void *data, size_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t crc = UINT32_MAX;
    size_t index;

    if (data == NULL && length != 0u)
        return 0u;
    for (index = 0u; index < length; index++) {
        uint32_t bit;

        crc ^= bytes[index];
        for (bit = 0u; bit < 8u; bit++)
            crc = (crc >> 1) ^
                  (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
    }
    return ~crc;
}

int agxw_backing_pool_v1_validate(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    struct agxw_backing_pool_v1 *out_header)
{
    const uint8_t *bytes = (const uint8_t *)header_page;
    struct agxw_backing_pool_v1 header;
    struct agxw_backing_pool_v1 crc_header;
    uint64_t resource_end;
    uint32_t crc;
    size_t index;

    if (header_page == NULL || out_header == NULL)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    if (header_page_size != (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE ||
        resource_size != AGXW_BACKING_POOL_V1_RESERVATION_SIZE ||
        (resource_base & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        !agxw_backing_pool_add(resource_base, resource_size, &resource_end))
        return AGXW_BACKING_POOL_ERR_RESOURCE;

    agxw_backing_pool_copy(&header, header_page, sizeof(header));
    for (index = sizeof(header); index < header_page_size; index++) {
        if (bytes[index] != 0u)
            return AGXW_BACKING_POOL_ERR_TRAILING;
    }
    if (header.signature != AGXW_BACKING_POOL_V1_SIGNATURE ||
        header.version != AGXW_BACKING_POOL_V1_VERSION ||
        header.structure_size != sizeof(header) ||
        header.reserved0 != 0u || header.reserved1 != 0u)
        return AGXW_BACKING_POOL_ERR_HEADER;
    if ((header.flags & AGXW_BACKING_POOL_V1_REQUIRED_FLAGS) !=
            AGXW_BACKING_POOL_V1_REQUIRED_FLAGS ||
        (header.flags & ~AGXW_BACKING_POOL_V1_KNOWN_FLAGS) != 0u ||
        ((header.gpu_initdata_size != 0u) !=
         ((header.flags & AGXW_BACKING_POOL_V1_FLAG_GPU_INITDATA_PRESENT) != 0u)) ||
        ((header.wireless_size != 0u) !=
         ((header.flags & AGXW_BACKING_POOL_V1_FLAG_WIRELESS_PRESENT) != 0u)))
        return AGXW_BACKING_POOL_ERR_FLAGS;
    if (header.chip_id != UINT32_C(0x6020) ||
        header.gpu_generation != 14u || header.gpu_variant != (uint8_t)'S')
        return AGXW_BACKING_POOL_ERR_IDENTITY;
    if (header.reservation_base != resource_base ||
        header.reservation_size != resource_size ||
        header.data_base != resource_base + AGXW_BACKING_POOL_V1_HEADER_SIZE ||
        header.data_size != AGXW_BACKING_POOL_V1_DATA_SIZE ||
        header.original_guest_top != resource_end ||
        header.guest_memory_base >= resource_base ||
        (header.guest_memory_base & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        header.physical_memory_top < header.original_guest_top ||
        header.page_shift != AGXW_BACKING_POOL_V1_PAGE_SHIFT ||
        header.page_count != AGXW_BACKING_POOL_V1_PAGE_COUNT)
        return AGXW_BACKING_POOL_ERR_GEOMETRY;
    if (!agxw_backing_pool_optional_range_valid(
            header.gpu_initdata_base, header.gpu_initdata_size,
            header.original_guest_top, header.physical_memory_top) ||
        !agxw_backing_pool_optional_range_valid(
            header.wireless_base, header.wireless_size,
            header.original_guest_top, header.physical_memory_top) ||
        agxw_backing_pool_ranges_overlap(
            header.gpu_initdata_base, header.gpu_initdata_size,
            header.wireless_base, header.wireless_size))
        return AGXW_BACKING_POOL_ERR_HANDOFF_RANGE;

    crc_header = header;
    crc = crc_header.header_crc32;
    crc_header.header_crc32 = 0u;
    if (crc == 0u ||
        agxw_backing_pool_crc32(&crc_header, sizeof(crc_header)) != crc)
        return AGXW_BACKING_POOL_ERR_CRC;

    *out_header = header;
    return AGXW_BACKING_POOL_OK;
}

int agxw_backing_pool_zone_stats(
    const uint32_t *bitmap_words,
    uint32_t bitmap_page_count,
    uint32_t first_page,
    uint32_t page_count,
    struct agxw_backing_pool_zone_stats *out_stats)
{
    struct agxw_backing_pool_zone_stats stats = {0};
    uint32_t current_free_run = 0u;
    uint32_t index;

    if (bitmap_words == NULL || out_stats == NULL || page_count == 0u ||
        first_page > bitmap_page_count ||
        page_count > bitmap_page_count - first_page)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;

    for (index = first_page; index < first_page + page_count; index++) {
        uint32_t mask = UINT32_C(1) << (index & 31u);

        if ((bitmap_words[index >> 5] & mask) != 0u) {
            stats.used_pages++;
            current_free_run = 0u;
        } else {
            stats.free_pages++;
            current_free_run++;
            if (current_free_run > stats.largest_free_run)
                stats.largest_free_run = current_free_run;
        }
    }
    *out_stats = stats;
    return AGXW_BACKING_POOL_OK;
}
