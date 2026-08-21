/* SPDX-License-Identifier: MIT */
#include "AppleSdHostAdmaCore.h"

#include <limits.h>
#include <string.h>

int ntasi_sdhost_build_adma2_v4(
    struct ntasi_sdhost_adma2_v4_descriptor *descriptors,
    size_t descriptor_capacity, const struct ntasi_sdhost_sg_element *elements,
    size_t element_count, uint64_t expected_transfer_length,
    size_t *descriptor_count)
{
    uint64_t total = 0;
    size_t used = 0;
    size_t element_index;

    if (descriptors == NULL || elements == NULL || descriptor_count == NULL ||
        descriptor_capacity == 0u || element_count == 0u ||
        expected_transfer_length == 0u)
        return NTASI_SDHOST_ADMA_ERR_ARGUMENT;
    if (descriptor_capacity >
        SIZE_MAX / sizeof(struct ntasi_sdhost_adma2_v4_descriptor))
        return NTASI_SDHOST_ADMA_ERR_CAPACITY;
    if (((uintptr_t)descriptors &
         (NTASI_SDHOST_ADMA2_TABLE_ALIGNMENT - 1u)) != 0u)
        return NTASI_SDHOST_ADMA_ERR_ALIGNMENT;
    *descriptor_count = 0u;
    memset(descriptors, 0,
           descriptor_capacity * sizeof(struct ntasi_sdhost_adma2_v4_descriptor));

    for (element_index = 0u; element_index < element_count; ++element_index) {
        uint64_t address = elements[element_index].address;
        uint32_t remaining = elements[element_index].length;

        if (remaining == 0u)
            return NTASI_SDHOST_ADMA_ERR_LENGTH;
        if ((address & 3u) != 0u)
            return NTASI_SDHOST_ADMA_ERR_ALIGNMENT;
        if (address > UINT64_MAX - (uint64_t)remaining)
            return NTASI_SDHOST_ADMA_ERR_RANGE;
        if (total > UINT64_MAX - (uint64_t)remaining)
            return NTASI_SDHOST_ADMA_ERR_RANGE;
        total += remaining;

        while (remaining != 0u) {
            struct ntasi_sdhost_adma2_v4_descriptor *descriptor;
            uint32_t chunk = remaining > NTASI_SDHOST_ADMA2_MAX_LENGTH
                                 ? NTASI_SDHOST_ADMA2_MAX_LENGTH
                                 : remaining;

            if (used == descriptor_capacity)
                return NTASI_SDHOST_ADMA_ERR_CAPACITY;
            descriptor = &descriptors[used++];
            descriptor->attributes =
                NTASI_SDHOST_ADMA2_VALID | NTASI_SDHOST_ADMA2_TRANSFER;
            descriptor->length = chunk == NTASI_SDHOST_ADMA2_MAX_LENGTH
                                     ? 0u
                                     : (uint16_t)chunk;
            descriptor->address_low = (uint32_t)address;
            descriptor->address_high = (uint32_t)(address >> 32);
            descriptor->reserved = 0u;
            address += chunk;
            remaining -= chunk;
        }
    }

    if (total != expected_transfer_length)
        return NTASI_SDHOST_ADMA_ERR_LENGTH;
    descriptors[used - 1u].attributes |= NTASI_SDHOST_ADMA2_END;
    *descriptor_count = used;
    return NTASI_SDHOST_ADMA_OK;
}
