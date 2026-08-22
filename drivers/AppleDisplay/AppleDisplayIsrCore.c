/* SPDX-License-Identifier: MIT */
#include "AppleDisplayIsrCore.h"

#include <string.h>

void asi_disp_isr_ring_init(struct asi_disp_isr_ring *ring)
{
    if (ring != NULL)
        memset(ring, 0, sizeof(*ring));
}

uint32_t asi_disp_isr_ring_used(const struct asi_disp_isr_ring *ring)
{
    if (ring == NULL)
        return 0;
    /* Unsigned wrap is well defined and head - tail stays correct across it,
     * which is why head/tail are free-running counters rather than indices. */
    return ring->head - ring->tail;
}

bool asi_disp_isr_ring_empty(const struct asi_disp_isr_ring *ring)
{
    return asi_disp_isr_ring_used(ring) == 0;
}

bool asi_disp_isr_ring_full(const struct asi_disp_isr_ring *ring)
{
    if (ring == NULL)
        return true;
    return asi_disp_isr_ring_used(ring) >= ASI_DISP_ISR_RING_CAPACITY;
}

bool asi_disp_isr_ring_push(struct asi_disp_isr_ring *ring, uint64_t payload,
                            uint32_t endpoint)
{
    uint32_t index;

    if (ring == NULL)
        return false;
    if (asi_disp_isr_ring_used(ring) >= ASI_DISP_ISR_RING_CAPACITY) {
        /* Drop the NEWEST rather than overwrite the oldest: the consumer may
         * be mid-read of the oldest slot, and corrupting a message the DPC is
         * already parsing is worse than losing one it never saw. */
        ring->dropped++;
        return false;
    }
    index = ring->head & (ASI_DISP_ISR_RING_CAPACITY - 1u);
    ring->entries[index].payload = payload;
    ring->entries[index].endpoint = endpoint;
    /* The platform layer issues the release barrier between filling the slot
     * and publishing it; head must become visible last. */
    ring->head++;
    ring->pushed++;
    return true;
}

bool asi_disp_isr_ring_pop(struct asi_disp_isr_ring *ring,
                           struct asi_disp_isr_message *out)
{
    uint32_t index;

    if (ring == NULL || out == NULL)
        return false;
    if (asi_disp_isr_ring_used(ring) == 0)
        return false;
    index = ring->tail & (ASI_DISP_ISR_RING_CAPACITY - 1u);
    *out = ring->entries[index];
    ring->tail++;
    ring->popped++;
    return true;
}

enum asi_disp_isr_action asi_disp_isr_classify(uint32_t drained,
                                               bool more_pending)
{
    /*
     * Draining nothing means the FIFO was empty on entry, so the interrupt
     * was not ours. Claiming it anyway would hide the real owner; and on a
     * level-triggered line, claiming without draining is precisely the storm.
     */
    if (drained == 0)
        return ASI_DISP_ISR_NOT_OURS;
    if (more_pending)
        return ASI_DISP_ISR_BUDGET_EXHAUSTED;
    return ASI_DISP_ISR_DRAINED;
}
