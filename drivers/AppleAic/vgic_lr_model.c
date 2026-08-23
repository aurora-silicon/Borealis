/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "vgic_lr_model.h"

uint32_t ntasi_vgic_nr_lrs_from_vtr(uint64_t vtr)
{
    uint32_t nr_lrs = (uint32_t)((vtr & 0x1fu) + 1u);
    if (nr_lrs > NTASI_VGIC_MAX_ENCODED_LRS)
        nr_lrs = NTASI_VGIC_MAX_ENCODED_LRS;
    return nr_lrs;
}

int ntasi_vgic_free_lr(uint64_t elrsr, uint32_t nr_lrs)
{
    uint64_t mask;

    if (nr_lrs == 0)
        return -1;
    /* nr_lrs is clamped to <= 8 by ntasi_vgic_nr_lrs_from_vtr, so the shift is
     * always in range; guard anyway to keep the model total for any input. */
    if (nr_lrs >= 64)
        mask = ~(uint64_t)0;
    else
        mask = ((uint64_t)1 << nr_lrs) - 1;

    elrsr &= mask;
    if (elrsr == 0)
        return -1;
    return __builtin_ctzll(elrsr);
}

void ntasi_vgic_ring_init(struct ntasi_vgic_ring *r)
{
    r->head = 0;
    r->tail = 0;
    r->dropped = 0;
}

bool ntasi_vgic_ring_push(struct ntasi_vgic_ring *r)
{
    if ((r->head - r->tail) < NTASI_VGIC_RING_SIZE) {
        r->head += 1;
        return true;
    }
    r->dropped += 1;
    return false;
}

bool ntasi_vgic_ring_pop(struct ntasi_vgic_ring *r)
{
    if (r->tail == r->head)
        return false;
    r->tail += 1;
    return true;
}
