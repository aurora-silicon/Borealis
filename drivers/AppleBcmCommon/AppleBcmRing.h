/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_RING_H
#define APPLE_BCM_RING_H

#include <stddef.h>
#include <stdint.h>

/*
 * Fixed-depth FIFO of fixed-size items, indices in the host struct.
 *
 * CONCURRENCY CONTRACT -- one external lock, nothing weaker.
 * ReserveWrite advances Write BEFORE the caller fills the slot, and no field
 * is volatile or barriered, so every operation requires external
 * serialization: a single lock covering the producer's reserve+fill and the
 * consumer's peek+copy+consume (Bluetooth holds EventLock across both). This
 * ring is NOT safe as a lock-free SPSC queue: on ARM64 a consumer could
 * observe the advanced Write and read a not-yet-filled slot, and the entry
 * load is ordered only by a control dependency, which does not order
 * load->load (the hazard hci_bcm4377.c's in-loop dma_rmb() exists for).
 *
 * Host-memory-only: never place the ring, its indices, or its buffer in
 * DMA-visible memory. Device-shared rings need an index-in-shared-memory
 * layout plus read barriers between the index load and the entry load.
 *
 * One slot is always kept empty to distinguish full from empty: a ring of
 * Depth N holds at most N-1 items (Depth >= 2, non-power-of-two is fine).
 */
typedef struct _APPLE_BCM_RING {
    uint8_t *Buffer;
    uint16_t Depth;
    uint16_t ItemSize;
    uint16_t Read;
    uint16_t Write;
} APPLE_BCM_RING;

int AppleBcmRingInitialize(APPLE_BCM_RING *Ring, void *Buffer,
                           uint16_t Depth, uint16_t ItemSize);
uint16_t AppleBcmRingReadable(const APPLE_BCM_RING *Ring);
uint16_t AppleBcmRingWritable(const APPLE_BCM_RING *Ring);
void *AppleBcmRingReserveWrite(APPLE_BCM_RING *Ring);
const void *AppleBcmRingPeekRead(const APPLE_BCM_RING *Ring);
int AppleBcmRingConsume(APPLE_BCM_RING *Ring);

#endif
