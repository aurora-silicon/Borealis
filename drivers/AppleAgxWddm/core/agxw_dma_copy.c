/* SPDX-License-Identifier: MIT */

#include "agxw_dma_copy.h"

#include <string.h>

static int agxw_dma_source_valid(const struct agxw_dma_copy_source *source)
{
    return source != NULL && source->read64 != NULL && source->read != NULL &&
           source->ttbat_physical != 0u &&
           source->vm_id > 0u &&
           source->vm_id < NTASI_AGX_UAT_NUM_CONTEXTS;
}

struct agxw_profile_read {
    const struct agxw_hardware_profile *profile;
    const struct agxw_dma_copy_source *source;
};
static int agxw_profile_read64(void *context, uint64_t address, uint64_t *value)
{
    const struct agxw_profile_read *read = context;
    unsigned bits = read->profile->uat.oas;
    if (bits && (address >= (UINT64_C(1) << bits) ||
                 (UINT64_C(1) << bits) - address < sizeof(*value)))
        return -1;
    return read->source->read64(read->source->context, address, value);
}

int agxw_dma_copy_from_gpu_profile(
    const struct agxw_hardware_profile *profile,
    const struct agxw_dma_copy_source *source,
    uint64_t gpu_va,
    void *destination,
    size_t size,
    uint64_t *failure_va)
{
    uint8_t *out = (uint8_t *)destination;
    size_t copied = 0u;
    struct agxw_profile_read reader = {profile, source};

    if (failure_va != NULL)
        *failure_va = gpu_va;
    if (!agxw_profile_valid(profile) || !agxw_dma_source_valid(source) || destination == NULL || size == 0u)
        return AGXW_DMA_COPY_ERR_ARGUMENT;
    /* Validate the whole 64-slot TTBAT before the generic walker adds a slot
     * offset. A callback-only bound cannot catch a base that wraps to zero. */
    if (profile->uat.oas) {
        const uint64_t physical_end = UINT64_C(1) << profile->uat.oas;
        const uint64_t ttbat_size = NTASI_AGX_UAT_NUM_CONTEXTS *
                                   sizeof(struct ntasi_agx_uat_slot_ttbs);
        if (source->ttbat_physical >= physical_end ||
            ttbat_size > physical_end - source->ttbat_physical)
            return AGXW_DMA_COPY_ERR_TRANSLATION;
    }
    /* User ASIDs inherit the context-0 TTBR1.  Refusing anything outside the
     * public user interval is therefore a security boundary: a hostile UMD
     * must not make the miniport copy firmware/kernel mappings and interpret
     * them as a command stream.  DMA buffers are byte ranges, so the mapping
     * validator's 16 KiB alignment rule intentionally does not apply here. */
    if (!agxw_profile_user_range(profile, gpu_va, size))
        return AGXW_DMA_COPY_ERR_RANGE;

    while (copied < size) {
        uint64_t current_va = gpu_va + (uint64_t)copied;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        size_t page_remaining =
            NTASI_AGX_UAT_PAGE_SIZE -
            (size_t)(current_va & (NTASI_AGX_UAT_PAGE_SIZE - 1u));
        size_t chunk = size - copied;
        int status;

        if (chunk > page_remaining)
            chunk = page_remaining;
        status = ntasi_agx_uat_walk(
            &profile->uat, agxw_profile_read64,
            &reader, source->ttbat_physical, source->vm_id,
            current_va, &physical, &leaf);
        if (status != NTASI_AGX_UAT_OK)
            return AGXW_DMA_COPY_ERR_TRANSLATION;
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_R) == 0u)
            return AGXW_DMA_COPY_ERR_PERMISSION;
        if (profile->uat.oas &&
            (physical >= (UINT64_C(1) << profile->uat.oas) ||
             chunk > (UINT64_C(1) << profile->uat.oas) - physical))
            return AGXW_DMA_COPY_ERR_TRANSLATION;
        if ((uint64_t)chunk > UINT64_MAX - physical ||
            source->read(source->context, physical, out + copied, chunk) != 0)
            return AGXW_DMA_COPY_ERR_READ;
        copied += chunk;
        if (failure_va != NULL)
            *failure_va = gpu_va + (uint64_t)copied;
    }
    return AGXW_DMA_COPY_OK;
}

int agxw_dma_fetch_command_profile(
    const struct agxw_hardware_profile *profile,
    const struct agxw_dma_copy_source *source,
    uint64_t gpu_va,
    uint32_t declared_size,
    void *cmdbuf_out,
    size_t cmdbuf_capacity,
    struct agxw_dma_header *header_out,
    uint64_t *failure_va)
{
    struct agxw_dma_header header;
    uint64_t total;
    int status;

    if (header_out != NULL)
        memset(header_out, 0, sizeof(*header_out));
    if (failure_va != NULL)
        *failure_va = gpu_va;
    if (!agxw_dma_source_valid(source) || header_out == NULL ||
        declared_size < sizeof(header))
        return AGXW_DMA_COPY_ERR_ARGUMENT;

    status = agxw_dma_copy_from_gpu_profile(
        profile, source, gpu_va, &header, sizeof(header), failure_va);
    if (status != AGXW_DMA_COPY_OK)
        return status;
    total = (uint64_t)sizeof(header) + (uint64_t)header.cmdbuf_size;
    if (header.magic != AGXW_DMA_MAGIC ||
        header.header_size != sizeof(header) || header.reserved != 0u ||
        header.cmdbuf_size == 0u ||
        header.cmdbuf_size > AGXW_MAX_CMDBUF_BYTES ||
        total != declared_size || total > UINT32_MAX ||
        header.cmdbuf_size > cmdbuf_capacity || cmdbuf_out == NULL ||
        gpu_va > UINT64_MAX - sizeof(header))
        return AGXW_DMA_COPY_ERR_HEADER;

    status = agxw_dma_copy_from_gpu_profile(
        profile, source, gpu_va + sizeof(header), cmdbuf_out,
        header.cmdbuf_size, failure_va);
    if (status != AGXW_DMA_COPY_OK)
        return status;
    *header_out = header;
    return AGXW_DMA_COPY_OK;
}

/* Existing callers retain the original G14 behavior and source layout. */
int agxw_dma_copy_from_gpu(const struct agxw_dma_copy_source *source,
    uint64_t gpu_va, void *destination, size_t size, uint64_t *failure_va)
{
    return agxw_dma_copy_from_gpu_profile(agxw_profile_lookup(AGXW_PROFILE_G14),
        source, gpu_va, destination, size, failure_va);
}
int agxw_dma_fetch_command(const struct agxw_dma_copy_source *source,
    uint64_t gpu_va, uint32_t declared_size, void *cmdbuf_out,
    size_t cmdbuf_capacity, struct agxw_dma_header *header_out,
    uint64_t *failure_va)
{
    return agxw_dma_fetch_command_profile(agxw_profile_lookup(AGXW_PROFILE_G14),
        source, gpu_va, declared_size, cmdbuf_out, cmdbuf_capacity, header_out,
        failure_va);
}
