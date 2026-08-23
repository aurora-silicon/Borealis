/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleDartWirelessHandoffCore.h"

#include <string.h>

uint32_t ntasi_dart_wireless_handoff_crc32(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xffffffffu;
    size_t index;
    unsigned bit;

    for (index = 0u; index < length; index++) {
        crc ^= data[index];
        for (bit = 0u; bit < 8u; bit++) {
            uint32_t mask = (uint32_t)0u - (crc & 1u);

            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

static uint16_t read_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_u64le(const uint8_t *p)
{
    return (uint64_t)read_u32le(p) | ((uint64_t)read_u32le(p + 4) << 32);
}

void ntasi_dart_wireless_handoff_decode(
    const uint8_t *bytes,
    struct ntasi_dart_wireless_handoff_descriptor *out)
{
    out->signature = read_u32le(bytes + 0);
    out->version = read_u16le(bytes + 4);
    out->structure_size = read_u16le(bytes + 6);
    out->flags = read_u32le(bytes + 8);
    out->sid = read_u16le(bytes + 12);
    out->page_shift = read_u16le(bytes + 14);
    out->reservation_base = read_u64le(bytes + 16);
    out->reservation_size = read_u64le(bytes + 24);
    out->guest_memory_top = read_u64le(bytes + 32);
    out->physical_memory_top = read_u64le(bytes + 40);
    out->dart_base = read_u64le(bytes + 48);
    out->l1_physical = read_u64le(bytes + 56);
    out->msi_l2_physical = read_u64le(bytes + 64);
    out->descriptor_physical = read_u64le(bytes + 72);
    out->l1_crc32 = read_u32le(bytes + 80);
    out->msi_l2_crc32 = read_u32le(bytes + 84);
    out->descriptor_crc32 = read_u32le(bytes + 88);
    out->reserved = read_u32le(bytes + 92);
}

/*
 * Recompute the descriptor's own self-CRC exactly as m1n1's
 * wireless_handoff_v2_descriptor_validate() does: copy the raw 96 bytes,
 * zero the 4-byte descriptor_crc32 field (offset 88) in the copy, then CRC
 * the whole 96-byte copy.
 */
static uint32_t descriptor_self_crc(const uint8_t *bytes)
{
    uint8_t copy[NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE];

    memcpy(copy, bytes, sizeof(copy));
    copy[88] = 0u;
    copy[89] = 0u;
    copy[90] = 0u;
    copy[91] = 0u;
    return ntasi_dart_wireless_handoff_crc32(copy, sizeof(copy));
}

int ntasi_dart_wireless_handoff_validate(
    const uint8_t *carveout,
    size_t carveout_length,
    uint64_t carveout_physical,
    uint64_t dart_physical_base,
    struct ntasi_dart_wireless_handoff_descriptor *out_descriptor)
{
    struct ntasi_dart_wireless_handoff_descriptor descriptor;
    uint32_t computed_crc;

    if (carveout == NULL ||
        carveout_length != (size_t)NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT;
    if ((carveout_physical &
         (NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES - 1u)) != 0u)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_ALIGN;
    if (carveout_physical >
        UINT64_MAX - NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT;

    ntasi_dart_wireless_handoff_decode(
        carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET, &descriptor);

    if (descriptor.signature != NTASI_DART_WIRELESS_HANDOFF_SIGNATURE)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_SIGNATURE;
    if (descriptor.version != NTASI_DART_WIRELESS_HANDOFF_VERSION)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_VERSION;
    if (descriptor.structure_size != NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_STRUCT_SIZE;
    if (descriptor.flags != NTASI_DART_WIRELESS_HANDOFF_FLAG_INSTALLED)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_FLAGS;
    if (descriptor.sid != NTASI_DART_WIRELESS_HANDOFF_SID)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_SID;
    if (descriptor.page_shift != NTASI_DART_WIRELESS_HANDOFF_PAGE_SHIFT)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_PAGE_SHIFT;
    if (descriptor.reserved != 0u)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVED_FIELD;
    if (descriptor.reservation_base != carveout_physical)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_BASE;
    if (descriptor.reservation_size !=
        NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_SIZE;
    if (descriptor.physical_memory_top <
        carveout_physical + NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_PHYSICAL_TOP;
    if (descriptor.l1_physical !=
        carveout_physical + NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_L1_PHYSICAL;
    if (descriptor.msi_l2_physical !=
        carveout_physical + NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_PHYSICAL;
    if (descriptor.descriptor_physical !=
        carveout_physical + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_PHYSICAL;
    if (descriptor.dart_base != dart_physical_base)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_DART_BASE;

    if (descriptor.descriptor_crc32 == 0u)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC;
    computed_crc = descriptor_self_crc(
        carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET);
    if (computed_crc != descriptor.descriptor_crc32)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC;

    computed_crc = ntasi_dart_wireless_handoff_crc32(
        carveout + NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET,
        NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES);
    if (computed_crc != descriptor.l1_crc32)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_L1_CRC;

    computed_crc = ntasi_dart_wireless_handoff_crc32(
        carveout + NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET,
        NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES);
    if (computed_crc != descriptor.msi_l2_crc32)
        return NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_CRC;

    if (out_descriptor != NULL)
        *out_descriptor = descriptor;
    return NTASI_DART_WIRELESS_HANDOFF_OK;
}
