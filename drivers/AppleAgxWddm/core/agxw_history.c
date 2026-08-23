/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_history.h"

#include <stddef.h>
#include <string.h>

struct agxw_history_header_wire {
    uint32_t render_cb_sequence;
    uint32_t num_timestamps;
    uint32_t private_data_size;
    uint32_t reserved;
};

_Static_assert(sizeof(struct agxw_history_header_wire) ==
                   AGXW_HISTORY_HEADER_SIZE,
               "DXGK history header wire size");

int agxw_history_format_64(
    const void *history_buffer,
    uint32_t history_buffer_size,
    void *formatted_buffer,
    uint32_t formatted_buffer_size,
    uint32_t offset,
    struct agxw_history_format_result *result)
{
    struct agxw_history_header_wire header;
    struct agxw_history_format_result next;
    const uint8_t *source;
    uint64_t timestamp_bytes;
    uint64_t required_bytes;
    uint32_t remaining;
    uint32_t capacity;
    uint32_t copied;

    if (history_buffer == NULL || result == NULL ||
        history_buffer_size < AGXW_HISTORY_HEADER_SIZE)
        return AGXW_HISTORY_ERR_ARGUMENT;

    memcpy(&header, history_buffer, sizeof(header));
    timestamp_bytes =
        (uint64_t)header.num_timestamps * AGXW_HISTORY_TIMESTAMP_SIZE;
    required_bytes = (uint64_t)AGXW_HISTORY_HEADER_SIZE +
        header.private_data_size + timestamp_bytes;
    if (header.reserved != 0u ||
        (header.private_data_size % AGXW_HISTORY_TIMESTAMP_SIZE) != 0u ||
        required_bytes > history_buffer_size ||
        (offset % AGXW_HISTORY_TIMESTAMP_SIZE) != 0u ||
        offset > timestamp_bytes)
        return AGXW_HISTORY_ERR_LAYOUT;

    remaining = header.num_timestamps -
        (offset / AGXW_HISTORY_TIMESTAMP_SIZE);
    capacity = formatted_buffer_size / AGXW_HISTORY_TIMESTAMP_SIZE;
    if (remaining != 0u && (formatted_buffer == NULL || capacity == 0u))
        return AGXW_HISTORY_ERR_OUTPUT;

    copied = remaining < capacity ? remaining : capacity;
    source = (const uint8_t *)history_buffer + AGXW_HISTORY_HEADER_SIZE +
        header.private_data_size + offset;
    if (copied != 0u)
        memcpy(formatted_buffer, source,
               (size_t)copied * AGXW_HISTORY_TIMESTAMP_SIZE);

    next.num_timestamps = copied;
    next.precision_bits = AGXW_HISTORY_PRECISION_BITS;
    next.next_offset = copied == remaining
        ? 0u
        : offset + copied * AGXW_HISTORY_TIMESTAMP_SIZE;
    *result = next;
    return AGXW_HISTORY_OK;
}
