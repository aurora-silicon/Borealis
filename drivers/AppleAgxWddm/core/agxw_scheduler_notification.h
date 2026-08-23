/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SCHEDULER_NOTIFICATION_H
#define AGXW_SCHEDULER_NOTIFICATION_H

/*
 * Allocation-free scheduler-terminal encoding shared by the WDDM platform
 * layer and its host tests.  Paging terminals are CPU-completed VidMm work,
 * not firmware outcomes: they survive an adapter-reset fence-epoch discard.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AGXW_SCHEDULER_NOTIFICATION_VALID  (UINT64_C(1) << 63)
#define AGXW_SCHEDULER_NOTIFICATION_PAGING (UINT64_C(1) << 33)
#define AGXW_SCHEDULER_NOTIFICATION_FAULT  (UINT64_C(1) << 32)

static inline uint64_t agxw_scheduler_notification_pack(
    uint32_t fence_id, bool fault, bool paging)
{
    return AGXW_SCHEDULER_NOTIFICATION_VALID |
           (paging ? AGXW_SCHEDULER_NOTIFICATION_PAGING : UINT64_C(0)) |
           (fault ? AGXW_SCHEDULER_NOTIFICATION_FAULT : UINT64_C(0)) |
           (uint64_t)fence_id;
}

static inline bool agxw_scheduler_notification_is_paging(uint64_t packed)
{
    return (packed & (AGXW_SCHEDULER_NOTIFICATION_VALID |
                      AGXW_SCHEDULER_NOTIFICATION_PAGING)) ==
           (AGXW_SCHEDULER_NOTIFICATION_VALID |
            AGXW_SCHEDULER_NOTIFICATION_PAGING);
}

/* Compact the logical ring in place, retaining only paging terminals and
 * preserving their FIFO order.  Starting the write cursor at head makes the
 * transformation safe even when the occupied interval wraps: write never
 * advances beyond the current read position in logical ring order. */
static inline bool agxw_scheduler_notification_retain_paging(
    uint64_t *entries, uint32_t capacity, uint32_t head, uint32_t count,
    uint32_t *retained_head, uint32_t *retained_tail,
    uint32_t *retained_count)
{
    uint32_t read_index;
    uint32_t write_index;
    uint32_t retained;
    uint32_t offset;

    if (entries == NULL || capacity == 0u || head >= capacity ||
        count > capacity || retained_head == NULL || retained_tail == NULL ||
        retained_count == NULL)
        return false;

    read_index = head;
    write_index = head;
    retained = 0u;
    for (offset = 0u; offset < count; offset++) {
        uint64_t packed = entries[read_index];

        read_index = (read_index + 1u) % capacity;
        if (!agxw_scheduler_notification_is_paging(packed))
            continue;
        entries[write_index] = packed;
        write_index = (write_index + 1u) % capacity;
        retained++;
    }
    read_index = write_index;
    for (offset = retained; offset < count; offset++) {
        entries[read_index] = UINT64_C(0);
        read_index = (read_index + 1u) % capacity;
    }

    *retained_head = retained != 0u ? head : 0u;
    *retained_tail = retained != 0u ? write_index : 0u;
    *retained_count = retained;
    return true;
}

#endif /* AGXW_SCHEDULER_NOTIFICATION_H */
