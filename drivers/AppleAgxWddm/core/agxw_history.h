/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_HISTORY_H
#define AGXW_HISTORY_H

#include <stdint.h>

#define AGXW_HISTORY_PRECISION_BITS 64u
#define AGXW_HISTORY_HEADER_SIZE 16u
#define AGXW_HISTORY_TIMESTAMP_SIZE 8u

enum agxw_history_status {
    AGXW_HISTORY_OK = 0,
    AGXW_HISTORY_ERR_ARGUMENT = -1,
    AGXW_HISTORY_ERR_LAYOUT = -2,
    AGXW_HISTORY_ERR_OUTPUT = -3,
};

struct agxw_history_format_result {
    uint32_t num_timestamps;
    uint32_t precision_bits;
    uint32_t next_offset;
};

/* Format a WDDM DXGK_HISTORY_BUFFER whose timestamp payload is already the
 * native 64-bit AGX command-time representation.  Offset is a byte offset in
 * the timestamp array, exactly as DXGKARG_FORMATHISTORYBUFFER defines it.
 * Output and result are committed only on success. */
int agxw_history_format_64(
    const void *history_buffer,
    uint32_t history_buffer_size,
    void *formatted_buffer,
    uint32_t formatted_buffer_size,
    uint32_t offset,
    struct agxw_history_format_result *result);

#endif /* AGXW_HISTORY_H */
