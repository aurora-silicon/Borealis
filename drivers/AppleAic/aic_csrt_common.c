/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic_csrt_common.h"

uint8_t ntasi_acpi_checksum(const uint8_t *data, size_t length)
{
    uint8_t sum = 0;
    size_t i;

    if (data == NULL)
        return UINT8_MAX;
    for (i = 0; i < length; ++i)
        sum = (uint8_t)(sum + data[i]);
    return sum;
}
