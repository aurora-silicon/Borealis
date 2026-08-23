/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_VGIC_LR_MODEL_H
#define NTASI_VGIC_LR_MODEL_H

/*
 * Host-side model of the vGIC list-register and overflow arithmetic added to
 * m1n1_windows by integration/m1n1/0003-vgic-listreg-count-and-overflow.patch.
 *
 * The firmware itself cannot be built on this host, so these pure functions
 * mirror the exact expressions the patch inserts. The unit test pins the bit
 * math (VTR decode, ELRSR masking, ring overflow accounting) before the change
 * is ever run on T6050 hardware. Keep this file and the patch in lockstep.
 */

#include <stdbool.h>
#include <stdint.h>

/* Largest LR index encodable by hv_vgic3_read_lr/write_lr (ICH_LR0..ICH_LR7). */
#define NTASI_VGIC_MAX_ENCODED_LRS 8u

/* Ring depth: mirrors VIRQ_QUEUE_SIZE in hv_vgic.h. Must be a power of two. */
#define NTASI_VGIC_RING_SIZE 32u

/*
 * Mirror of:
 *   vgic_nr_lrs = (u32)((mrs(ICH_VTR_EL2) & 0x1f) + 1);
 *   if (vgic_nr_lrs > 8) vgic_nr_lrs = 8;
 * ICH_VTR_EL2.ListRegs is bits [4:0] and encodes (implemented count - 1).
 */
uint32_t ntasi_vgic_nr_lrs_from_vtr(uint64_t vtr);

/*
 * Mirror of hv_vgic3_get_free_lr():
 *   elrsr = mrs(ICH_ELRSR_EL2) & (((u64)1 << vgic_nr_lrs) - 1);
 *   if (!elrsr) return -1;
 *   return __builtin_ctzll(elrsr);
 * A free (deactivatable) LR is a set bit; bits at or above nr_lrs are masked
 * off so an index we cannot address is never returned. Returns -1 if none.
 */
int ntasi_vgic_free_lr(uint64_t elrsr, uint32_t nr_lrs);

/* Ring mirroring virq_queue_t push accounting (head/tail/dropped). */
struct ntasi_vgic_ring {
    uint32_t head;
    uint32_t tail;
    uint32_t dropped;
};

void ntasi_vgic_ring_init(struct ntasi_vgic_ring *r);

/*
 * Mirror of virq_queue_push(): returns true if enqueued, false if the ring was
 * full. On a full ring it bumps dropped instead of silently discarding.
 */
bool ntasi_vgic_ring_push(struct ntasi_vgic_ring *r);

/* Mirror of virq_queue_pop(): returns true if an entry was removed. */
bool ntasi_vgic_ring_pop(struct ntasi_vgic_ring *r);

#endif
