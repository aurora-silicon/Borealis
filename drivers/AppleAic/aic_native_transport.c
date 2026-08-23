/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic_native_transport.h"

#include <limits.h>

static uint16_t load_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_le64(const uint8_t *p)
{
    uint64_t value = 0;
    uint32_t i;

    for (i = 0; i < 8; ++i)
        value |= (uint64_t)p[i] << (i * 8u);
    return value;
}

static bool is_power_of_two(uint32_t value)
{
    return value != 0 && (value & (value - 1u)) == 0;
}

static bool checksum_is_valid(const uint8_t *bytes, size_t size)
{
    uint32_t sum = 0;
    size_t i;

    for (i = 0; i < size; ++i)
        sum = (sum + bytes[i]) & UINT32_C(0xff);
    return sum == 0;
}

static bool intervals_overlap(struct ntasi_aic_native_irq_interval a,
                              struct ntasi_aic_native_irq_interval b)
{
    return a.first < b.last && b.first < a.last;
}

static bool interval_is_occupied(
    struct ntasi_aic_native_private_range candidate,
    const struct ntasi_aic_native_irq_interval *occupied,
    size_t occupied_count)
{
    size_t i;
    struct ntasi_aic_native_irq_interval candidate_interval = {
        candidate.first,
        candidate.last,
    };

    for (i = 0; i < occupied_count; ++i) {
        if (intervals_overlap(candidate_interval, occupied[i]))
            return true;
    }
    return false;
}

static int validate_occupied_intervals(
    uint32_t nr_irq, const struct ntasi_aic_native_irq_interval *occupied,
    size_t occupied_count)
{
    size_t i;
    size_t j;

    if (occupied_count != 0 && occupied == NULL)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT;
    for (i = 0; i < occupied_count; ++i) {
        if (occupied[i].first < NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ ||
            occupied[i].first >= occupied[i].last ||
            occupied[i].last > nr_irq)
            return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
        for (j = i + 1; j < occupied_count; ++j) {
            if (intervals_overlap(occupied[i], occupied[j]))
                return NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION;
        }
    }
    return NTASI_AIC_NATIVE_TRANSPORT_OK;
}

int ntasi_aic_native_transport_parse(
    const uint8_t *bytes, size_t size, uint32_t flat_irq_limit,
    struct ntasi_aic_native_transport_table *table)
{
    uint16_t version;
    uint16_t header_size;
    uint32_t total_size;
    uint32_t flags;
    uint64_t shared_page_pa;
    uint32_t shared_page_size;
    uint32_t cpu_stride;
    uint32_t cpu_count;
    uint32_t doorbell_count;
    uint64_t entry_bytes;
    uint64_t expected_size;
    uint32_t i;

    if (bytes == NULL || table == NULL)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT;
    *table = (struct ntasi_aic_native_transport_table){0};
    if (size < (size_t)NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_SIZE;
    if (load_le32(bytes + 0) != NTASI_AIC_NATIVE_TRANSPORT_SIGNATURE)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT;

    version = load_le16(bytes + 4);
    header_size = load_le16(bytes + 6);
    total_size = load_le32(bytes + 8);
    flags = load_le32(bytes + 12);
    shared_page_pa = load_le64(bytes + 16);
    shared_page_size = load_le32(bytes + 24);
    cpu_stride = load_le32(bytes + 28);
    cpu_count = load_le32(bytes + 32);
    doorbell_count = load_le32(bytes + 36);

    if (size > (size_t)UINT32_MAX || total_size != (uint32_t)size)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_SIZE;
    if (!checksum_is_valid(bytes, size))
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT;
    if (version != NTASI_AIC_NATIVE_TRANSPORT_VERSION ||
        header_size != NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE || flags != 0 ||
        bytes[41] != 0 || bytes[42] != 0 || bytes[43] != 0 ||
        load_le32(bytes + 44) != 0)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT;
    if (doorbell_count != cpu_count)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT;
    if (flat_irq_limit <= NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ ||
        cpu_count == 0 || cpu_count > NTASI_AIC_NATIVE_TRANSPORT_MAX_CPUS ||
        cpu_stride < NTASI_AIC_NATIVE_TRANSPORT_MIN_CPU_STRIDE ||
        !is_power_of_two(NTASI_AIC_NATIVE_TRANSPORT_CPU_STRIDE_ALIGNMENT) ||
        (cpu_stride % NTASI_AIC_NATIVE_TRANSPORT_CPU_STRIDE_ALIGNMENT) != 0 ||
        (cpu_stride % NTASI_AIC_NATIVE_TRANSPORT_ENTRY_SIZE) != 0)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
    if (shared_page_pa == 0 ||
        (shared_page_pa % NTASI_AIC_NATIVE_TRANSPORT_PAGE_SIZE) != 0 ||
        shared_page_size == 0 ||
        (shared_page_size % NTASI_AIC_NATIVE_TRANSPORT_PAGE_SIZE) != 0)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;

    entry_bytes = (uint64_t)cpu_count * (uint64_t)cpu_stride;
    expected_size = (uint64_t)NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE +
                    entry_bytes;
    if (expected_size > UINT32_MAX || (uint64_t)total_size != expected_size ||
        total_size > NTASI_AIC_NATIVE_TRANSPORT_MAX_TABLE_SIZE ||
        entry_bytes > (uint64_t)shared_page_size ||
        shared_page_pa > UINT64_MAX - (uint64_t)shared_page_size)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_SIZE;
    for (i = 0; i < cpu_count; ++i) {
        size_t offset = (size_t)NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE +
                        (size_t)i * (size_t)cpu_stride;
        uint64_t mpidr = load_le64(bytes + offset);
        uint32_t flat_irq = load_le32(bytes + offset + 8);
        uint8_t target_code = bytes[offset + 12];
        uint32_t reserved = load_le32(bytes + offset + 12) & UINT32_C(0xffffff00);
        uint32_t j;

        if (target_code >= 16 || reserved != 0 ||
            flat_irq < NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ ||
            flat_irq >= flat_irq_limit)
            return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
        for (j = 0; j < i; ++j) {
            if (table->cpus[j].mpidr == mpidr ||
                table->cpus[j].flat_irq == flat_irq ||
                table->cpus[j].target_code == target_code)
                return NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION;
        }
        table->cpus[i] = (struct ntasi_aic_native_transport_cpu){
            mpidr,
            flat_irq,
            target_code,
        };
    }

    table->flags = flags;
    table->shared_page_pa = shared_page_pa;
    table->shared_page_size = shared_page_size;
    table->cpu_stride = cpu_stride;
    table->cpu_count = cpu_count;
    table->doorbell_count = doorbell_count;
    return NTASI_AIC_NATIVE_TRANSPORT_OK;
}

int ntasi_aic_native_transport_find_cpu(
    const struct ntasi_aic_native_transport_table *table, uint64_t mpidr,
    uint32_t *flat_irq, uint8_t *target_code)
{
    uint32_t i;

    if (table == NULL || flat_irq == NULL || target_code == NULL ||
        table->cpu_count > NTASI_AIC_NATIVE_TRANSPORT_MAX_CPUS ||
        table->doorbell_count != table->cpu_count)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT;
    for (i = 0; i < table->cpu_count; ++i) {
        if (table->cpus[i].mpidr == mpidr) {
            *flat_irq = table->cpus[i].flat_irq;
            *target_code = table->cpus[i].target_code;
            return NTASI_AIC_NATIVE_TRANSPORT_OK;
        }
    }
    return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
}

int ntasi_aic_native_carve_private_range(
    uint32_t nr_irq, uint32_t requested_count, uint32_t alignment,
    const struct ntasi_aic_native_irq_interval *occupied,
    size_t occupied_count, struct ntasi_aic_native_private_range *range)
{
    uint64_t candidate;
    int status;

    if (range == NULL || requested_count == 0 ||
        nr_irq <= NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ ||
        requested_count >
            nr_irq - NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ ||
        !is_power_of_two(alignment))
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT;
    status = validate_occupied_intervals(nr_irq, occupied, occupied_count);
    if (status != NTASI_AIC_NATIVE_TRANSPORT_OK)
        return status;

    candidate = ((uint64_t)nr_irq - (uint64_t)requested_count) &
                ~((uint64_t)alignment - 1u);
    while (candidate >= NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ) {
        struct ntasi_aic_native_private_range candidate_range = {
            (uint32_t)candidate,
            (uint32_t)(candidate + (uint64_t)requested_count),
        };

        if (!interval_is_occupied(candidate_range, occupied, occupied_count)) {
            *range = candidate_range;
            return NTASI_AIC_NATIVE_TRANSPORT_OK;
        }
        if (candidate < (uint64_t)alignment)
            break;
        candidate -= (uint64_t)alignment;
    }
    return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
}

int ntasi_aic_native_transport_validate_private_range(
    const struct ntasi_aic_native_transport_table *table,
    const struct ntasi_aic_native_private_range *range, uint32_t nr_irq)
{
    uint32_t i;
    uint32_t j;

    if (table == NULL || range == NULL ||
        table->cpu_count > NTASI_AIC_NATIVE_TRANSPORT_MAX_CPUS)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT;
    if (range->first < NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ ||
        range->first >= range->last || range->last > nr_irq ||
        table->cpu_count != table->doorbell_count ||
        table->cpu_count != range->last - range->first)
        return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
    for (i = 0; i < table->cpu_count; ++i) {
        if (table->cpus[i].flat_irq < range->first ||
            table->cpus[i].flat_irq >= range->last)
            return NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE;
        for (j = i + 1; j < table->cpu_count; ++j) {
            if (table->cpus[i].flat_irq == table->cpus[j].flat_irq)
                return NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION;
        }
    }
    return NTASI_AIC_NATIVE_TRANSPORT_OK;
}
