/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHOST_ADMA_CORE_H
#define NTASI_APPLE_SDHOST_ADMA_CORE_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_SDHOST_ADMA2_V4_DESCRIPTOR_SIZE 16u
#define NTASI_SDHOST_ADMA2_TABLE_ALIGNMENT     4u
#define NTASI_SDHOST_ADMA2_MAX_LENGTH         65536u
#define NTASI_SDHOST_ADMA2_VALID              0x0001u
#define NTASI_SDHOST_ADMA2_END                0x0002u
#define NTASI_SDHOST_ADMA2_TRANSFER           0x0020u

enum ntasi_sdhost_adma_status {
    NTASI_SDHOST_ADMA_OK = 0,
    NTASI_SDHOST_ADMA_ERR_ARGUMENT = -120,
    NTASI_SDHOST_ADMA_ERR_ALIGNMENT = -121,
    NTASI_SDHOST_ADMA_ERR_CAPACITY = -122,
    NTASI_SDHOST_ADMA_ERR_LENGTH = -123,
    NTASI_SDHOST_ADMA_ERR_RANGE = -124,
};

struct ntasi_sdhost_sg_element {
    uint64_t address;
    uint32_t length;
};

/* SDHCI 4.x selects the 128-bit ADMA2 format in 64-bit address mode. The
 * descriptor table address itself retains the architectural 4-byte alignment
 * requirement; entry size does not raise it to 16 bytes. */
struct ntasi_sdhost_adma2_v4_descriptor {
    uint16_t attributes;
    uint16_t length;
    uint32_t address_low;
    uint32_t address_high;
    uint32_t reserved;
};

_Static_assert(sizeof(struct ntasi_sdhost_adma2_v4_descriptor) ==
                   NTASI_SDHOST_ADMA2_V4_DESCRIPTOR_SIZE,
               "SDHCI v4 ADMA2 descriptor size");

/*
 * Convert an SDPORT-style physical scatter/gather list directly into the
 * controller's descriptor table. Payload bytes are never copied. A 64-KiB
 * chunk is encoded with a zero length field as required by ADMA2.
 */
int ntasi_sdhost_build_adma2_v4(
    struct ntasi_sdhost_adma2_v4_descriptor *descriptors,
    size_t descriptor_capacity, const struct ntasi_sdhost_sg_element *elements,
    size_t element_count, uint64_t expected_transfer_length,
    size_t *descriptor_count);

#endif
