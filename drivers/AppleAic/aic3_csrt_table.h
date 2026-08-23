/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_CSRT_TABLE_H
#define NTASI_AIC3_CSRT_TABLE_H

#include <stddef.h>
#include <stdint.h>

#include "aic_csrt_common.h"
#include "aic3_csrt.h"

#define NTASI_AIC3_CSRT_TABLE_SIZE                                           \
    (NTASI_CSRT_HEADER_SIZE + NTASI_CSRT_GROUP_HEADER_SIZE +                 \
     NTASI_CSRT_DESCRIPTOR_HEADER_SIZE +                                    \
     (uint32_t)sizeof(struct ntasi_aic3_csrt_v1))

/* Emit one standards-conforming CSRT containing one AIC3 controller group. */
int ntasi_aic3_csrt_build(uint8_t *table, size_t capacity,
                          const struct ntasi_aic3_csrt_v1 *payload,
                          size_t *table_length);

/*
 * Validate the complete ACPI/CSRT envelope and copy out the AIC3 vendor data.
 * The returned payload must still pass ntasi_aic3_layout_from_csrt() before
 * any MMIO mapping or private HAL registration is attempted.
 */
int ntasi_aic3_csrt_parse(const uint8_t *table, size_t table_length,
                          struct ntasi_aic3_csrt_v1 *payload);

#endif
