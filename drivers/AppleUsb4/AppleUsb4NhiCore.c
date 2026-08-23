/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple USB4 NHI ring geometry and descriptor codec.
 * See AppleUsb4NhiCore.h for why this is not the generic Thunderbolt NHI and
 * not the t8103 one either.
 */

#include "AppleUsb4NhiCore.h"

int ntasi_usb4_nhi_validate_geometry(uint64_t nhi_window_size, uint64_t pdf_window_size,
                                     uint32_t ring_count)
{
    if (ring_count == 0 || ring_count > NTASI_USB4_RING_COUNT)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    /* The identity that pins the stride. `/arm-io/acio1` reg[1] is 0x30004
     * bytes and 0x30004 == 12 * 0x4000 + 4. If a future part uses the packed
     * t8103 stride this refuses here, at probe, rather than by scribbling on
     * the wrong ring's control register at run time. */
    const uint64_t expected_pdf =
        (uint64_t)ring_count * NTASI_USB4_RING_STRIDE + sizeof(uint32_t);
    if (pdf_window_size != expected_pdf)
        return NTASI_USB4_NHI_ERR_GEOMETRY;

    /* The RX block starts higher than the TX block, so bounding the RX end
     * bounds both. */
    const uint64_t required_nhi =
        (uint64_t)NTASI_USB4_RX_RING_BASE + (uint64_t)ring_count * NTASI_USB4_RING_STRIDE;
    if (nhi_window_size < required_nhi)
        return NTASI_USB4_NHI_ERR_GEOMETRY;

    return NTASI_USB4_NHI_OK;
}

static int ring_block_offset(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                             uint32_t *offset)
{
    if (!offset || ring >= NTASI_USB4_RING_COUNT)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    if (direction != NTASI_USB4_RING_TX && direction != NTASI_USB4_RING_RX)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    const uint32_t base =
        direction == NTASI_USB4_RING_TX ? NTASI_USB4_TX_RING_BASE : NTASI_USB4_RX_RING_BASE;
    *offset = base + ring * NTASI_USB4_RING_STRIDE;
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_ring_offset(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                               uint32_t *offset)
{
    return ring_block_offset(direction, ring, offset);
}

int ntasi_usb4_nhi_pdf_offset(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                              uint32_t *offset)
{
    /* Same arithmetic, different window. Kept separate on purpose -- see the
     * header. */
    return ring_block_offset(direction, ring, offset);
}

int ntasi_usb4_nhi_irq_index(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                             uint32_t ring_count, uint32_t *index)
{
    if (!index || ring_count == 0 || ring_count > NTASI_USB4_RING_COUNT ||
        ring >= ring_count)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    if (direction != NTASI_USB4_RING_TX && direction != NTASI_USB4_RING_RX)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    *index = direction == NTASI_USB4_RING_TX ? ring : ring + ring_count;
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_size_value(uint32_t entries, uint32_t *value)
{
    if (!value || entries == 0 || entries > 0xffffu)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    *value = entries;
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_control_value(enum ntasi_usb4_ring_direction direction, bool raw,
                                 uint32_t *value)
{
    if (!value)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    if (direction != NTASI_USB4_RING_TX && direction != NTASI_USB4_RING_RX)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    /* RAW is an RX-only mode. Setting it on a TX ring is not a harmless extra
     * bit; it is a bit whose TX meaning is undocumented. */
    if (raw && direction != NTASI_USB4_RING_RX)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    *value = NTASI_USB4_RING_ENABLE | (raw ? NTASI_USB4_RX_RAW_MODE : 0u);
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_rx_pdf_value(enum ntasi_usb4_ring_direction direction, uint16_t sof_mask,
                                uint16_t eof_mask, uint32_t *value)
{
    if (!value || direction != NTASI_USB4_RING_RX)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    *value = ((uint32_t)sof_mask << 16) | (uint32_t)eof_mask;
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_seed_tx(struct ntasi_usb4_descriptor *descriptor, uint64_t iova,
                           uint32_t length, uint8_t pdf)
{
    if (!descriptor || length == 0 || length > 0xfffu || pdf > 0xfu)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    descriptor->address = iova;
    /* [11:0] length, [15:12] EOF/PDF, [19:16] SOF, plus the software seed bit
     * that distinguishes "we filled this in" from "hardware wrote back". */
    descriptor->metadata = (length & 0xfffu) | ((uint32_t)pdf << 12) |
                           ((uint32_t)pdf << 16) | NTASI_USB4_DESC_SW_SEED;
    descriptor->reserved = 0;
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_seed_rx(struct ntasi_usb4_descriptor *descriptor, uint64_t iova,
                           uint32_t capacity)
{
    if (!descriptor || capacity == 0 || capacity > 0xfffu)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    descriptor->address = iova;
    /* Capacity only. The completion bit must be CLEAR on a posted buffer:
     * it is how the driver later tells a written-back descriptor from one the
     * hardware has not touched, and seeding it set makes every buffer look
     * instantly complete. */
    descriptor->metadata = capacity & 0xfffu;
    descriptor->reserved = 0;
    return NTASI_USB4_NHI_OK;
}

bool ntasi_usb4_nhi_descriptor_complete(const struct ntasi_usb4_descriptor *descriptor)
{
    return descriptor && (descriptor->metadata & NTASI_USB4_DESC_COMPLETE) != 0;
}

int ntasi_usb4_nhi_parse_rx(const struct ntasi_usb4_descriptor *descriptor, uint32_t capacity,
                            uint32_t *length, uint8_t *pdf, bool *complete)
{
    if (!descriptor || !length || !pdf || !complete || capacity == 0)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    const uint32_t metadata = descriptor->metadata;
    *complete = (metadata & NTASI_USB4_DESC_COMPLETE) != 0;
    const uint32_t reported = metadata & 0xfffu;
    *pdf = (uint8_t)((metadata >> 12) & 0xfu);

    /* A frame longer than the buffer posted for it is not a short read to be
     * clamped; it means the hardware and this driver disagree about the
     * buffer, and every byte the caller then reads past `capacity` is someone
     * else's memory. Refuse, and let the caller fail the transaction. */
    if (*complete && reported > capacity) {
        *length = 0;
        return NTASI_USB4_NHI_ERR_RANGE;
    }

    *length = reported;
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_doorbell(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                            uint32_t index, uint32_t ring_entries, uint32_t *offset,
                            uint32_t *value)
{
    if (!offset || !value || ring_entries == 0 || ring_entries > 0xffffu)
        return NTASI_USB4_NHI_ERR_ARGUMENT;
    if (index >= ring_entries)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    uint32_t block = 0;
    const int status = ring_block_offset(direction, ring, &block);
    if (status != NTASI_USB4_NHI_OK)
        return status;

    *offset = block + NTASI_USB4_RING_SIZE;
    /* [31:16] producer index, [15:0] ring size. The size is re-stated on every
     * doorbell because the register carries both fields and a partial write
     * would zero the geometry. */
    *value = (index << 16) | (ring_entries & 0xffffu);
    return NTASI_USB4_NHI_OK;
}

int ntasi_usb4_nhi_irq_bit(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                           uint32_t ring_count, uint32_t *mask)
{
    if (!mask)
        return NTASI_USB4_NHI_ERR_ARGUMENT;

    uint32_t index = 0;
    const int status = ntasi_usb4_nhi_irq_index(direction, ring, ring_count, &index);
    if (status != NTASI_USB4_NHI_OK)
        return status;
    if (index >= 32)
        return NTASI_USB4_NHI_ERR_RANGE;

    *mask = 1u << index;
    return NTASI_USB4_NHI_OK;
}
