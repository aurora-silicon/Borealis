/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC1_CSRT_TABLE_H
#define NTASI_AIC1_CSRT_TABLE_H

#include <stddef.h>
#include <stdint.h>

#include "aic1_csrt.h"
#include "aic_csrt_common.h"

#define NTASI_AIC1_CSRT_TABLE_SIZE                                           \
    (NTASI_CSRT_HEADER_SIZE + NTASI_CSRT_GROUP_HEADER_SIZE +                 \
     NTASI_CSRT_DESCRIPTOR_HEADER_SIZE +                                    \
     (uint32_t)sizeof(struct ntasi_aic1_csrt_v1))

int ntasi_aic1_csrt_build(uint8_t *table, size_t capacity,
                          const struct ntasi_aic1_csrt_v1 *payload,
                          size_t *table_length);
int ntasi_aic1_csrt_parse(const uint8_t *table, size_t table_length,
                          struct ntasi_aic1_csrt_v1 *payload);

#endif
