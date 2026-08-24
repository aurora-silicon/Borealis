/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_CSRT_COMMON_H
#define NTASI_AIC_CSRT_COMMON_H

#include <stddef.h>
#include <stdint.h>

#define NTASI_CSRT_HEADER_SIZE UINT32_C(36)
#define NTASI_CSRT_GROUP_HEADER_SIZE UINT32_C(24)
#define NTASI_CSRT_DESCRIPTOR_HEADER_SIZE UINT32_C(12)

#define NTASI_CSRT_VENDOR_ID UINT32_C(0x4c505041) /* "APPL" */
#define NTASI_CSRT_SUBVENDOR_ID UINT32_C(0x5341544e) /* "NTAS" */
#define NTASI_CSRT_DEVICE_ID UINT16_C(0x0008)
#define NTASI_CSRT_SUBDEVICE_ID UINT16_C(0x0001)
#define NTASI_CSRT_GROUP_REVISION UINT16_C(1)

#define NTASI_CSRT_RESOURCE_TYPE_INTERRUPT UINT16_C(1)
#define NTASI_CSRT_RESOURCE_SUBTYPE_CONTROLLER UINT16_C(1)
#define NTASI_CSRT_CONTROLLER_UID UINT32_C(0)

/*
 * Wire format of the optional published-GSIV <-> physical-AIC-line alias tail
 * that may follow the fixed 144-byte vendor payload inside the CSRT
 * interrupt-controller descriptor. See aic_native.h for the full format
 * comment and the backward-compatibility rule (absent tail == zero aliases ==
 * pre-alias behavior).
 *
 * These live HERE, not per generation, because there is exactly ONE wire
 * format: the HAL's ntasi_aic_native_parse_alias_tail() decodes the tail
 * without ever looking at the AIC generation, so an AIC3 table that spelled
 * "ALI2" differently from an AIC2 one would parse as garbage rather than as a
 * different dialect. AIC2's NTASI_AIC2_CSRT_ALIAS_* names are defined from
 * these so the two cannot drift apart.
 */
#define NTASI_CSRT_ALIAS_SIGNATURE UINT32_C(0x32494c41) /* "ALI2" */
#define NTASI_CSRT_ALIAS_VERSION UINT16_C(1)
#define NTASI_CSRT_ALIAS_HEADER_SIZE 16u
#define NTASI_CSRT_ALIAS_ENTRY_SIZE 8u
#define NTASI_CSRT_ALIAS_MAX_COUNT 64u

struct ntasi_csrt_alias_entry_v1 {
    uint32_t published_gsiv;
    uint32_t physical_irq;
};

enum ntasi_csrt_status {
    NTASI_CSRT_OK = 0,
    NTASI_CSRT_ERR_ARGUMENT = -1,
    NTASI_CSRT_ERR_SIZE = -2,
    NTASI_CSRT_ERR_HEADER = -3,
    NTASI_CSRT_ERR_CHECKSUM = -4,
    NTASI_CSRT_ERR_ID = -5,
    NTASI_CSRT_ERR_DESCRIPTOR = -6,
    NTASI_CSRT_ERR_PAYLOAD = -7,
    NTASI_CSRT_ERR_ALIAS = -8,
};

uint8_t ntasi_acpi_checksum(const uint8_t *data, size_t length);

#endif
