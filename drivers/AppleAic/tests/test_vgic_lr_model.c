/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../vgic_lr_model.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("vgic-model: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_vtr_decode(void)
{
    /* ListRegs field encodes count-minus-one. */
    check(ntasi_vgic_nr_lrs_from_vtr(0) == 1, "vtr 0 -> 1 LR");
    check(ntasi_vgic_nr_lrs_from_vtr(3) == 4, "vtr 3 -> 4 LRs");
    check(ntasi_vgic_nr_lrs_from_vtr(7) == 8, "vtr 7 -> 8 LRs");
    /* Implementations reporting more than 8 clamp to 8 (encoder limit). */
    check(ntasi_vgic_nr_lrs_from_vtr(15) == 8, "vtr 15 -> clamp 8");
    check(ntasi_vgic_nr_lrs_from_vtr(0x1f) == 8, "vtr 31 -> clamp 8");
    /* Bits above [4:0] (e.g. PREbits/IDbits/PRIbits) must not affect the count. */
    check(ntasi_vgic_nr_lrs_from_vtr(0xdeadbe07ull) == 8, "vtr high bits ignored");
    check(ntasi_vgic_nr_lrs_from_vtr(0xffffffff00000003ull) == 4,
          "vtr high bits ignored (4)");
}

static void test_free_lr(void)
{
    /* No free LRs. */
    check(ntasi_vgic_free_lr(0x00, 8) == -1, "elrsr 0 -> none");
    /* Lowest free bit wins. */
    check(ntasi_vgic_free_lr(0xff, 8) == 0, "elrsr ff -> lr0");
    check(ntasi_vgic_free_lr(0x02, 8) == 1, "elrsr bit1 -> lr1");
    check(ntasi_vgic_free_lr(0x80, 8) == 7, "elrsr bit7 -> lr7");
    /* A set bit at or above the implemented count must be masked out, never
     * returned: this is the correctness point of the patch. With 4 LRs, only
     * bits 0..3 are eligible. */
    check(ntasi_vgic_free_lr(0x100, 8) == -1, "bit8 masked when 8 LRs");
    check(ntasi_vgic_free_lr(0x10, 4) == -1, "bit4 masked when 4 LRs");
    check(ntasi_vgic_free_lr(0x30, 4) == -1, "bits4-5 masked when 4 LRs");
    check(ntasi_vgic_free_lr(0x0c, 4) == 2, "bit2 eligible when 4 LRs");
    /* A mix of eligible and ineligible bits must still pick the lowest eligible
     * one: bit3 (eligible) below bit4 (masked) with 4 LRs. */
    check(ntasi_vgic_free_lr(0x18, 4) == 3, "bit3 eligible, bit4 masked, 4 LRs");
    /* nr_lrs of 0 is degenerate but must be total. */
    check(ntasi_vgic_free_lr(0xff, 0) == -1, "nr_lrs 0 -> none");
}

static void test_ring_overflow(void)
{
    struct ntasi_vgic_ring r;
    ntasi_vgic_ring_init(&r);

    for (uint32_t i = 0; i < NTASI_VGIC_RING_SIZE; i++)
        check(ntasi_vgic_ring_push(&r), "push within capacity");
    check(r.dropped == 0, "no drops while filling");

    /* Overflow: push fails and is counted, not silently lost. */
    check(!ntasi_vgic_ring_push(&r), "push on full returns false");
    check(r.dropped == 1, "overflow counted");
    check(!ntasi_vgic_ring_push(&r), "second overflow returns false");
    check(r.dropped == 2, "overflow counted again");

    /* Draining one slot makes room; the drop count is sticky. */
    check(ntasi_vgic_ring_pop(&r), "pop from full");
    check(ntasi_vgic_ring_push(&r), "push after pop");
    check(r.dropped == 2, "drop count not reset by successful push");

    /* Drain fully. */
    for (uint32_t i = 0; i < NTASI_VGIC_RING_SIZE; i++)
        check(ntasi_vgic_ring_pop(&r), "pop remaining");
    check(!ntasi_vgic_ring_pop(&r), "pop on empty returns false");

    /* head/tail index arithmetic must survive wraparound of the 32-bit
     * counters past 2^32; model the same unsigned-subtraction depth test. */
    r.head = 0xfffffff0u;
    r.tail = 0xfffffff0u;
    for (uint32_t i = 0; i < NTASI_VGIC_RING_SIZE; i++)
        check(ntasi_vgic_ring_push(&r), "push across counter wrap");
    check(!ntasi_vgic_ring_push(&r), "full across counter wrap");
}

int main(void)
{
    test_vtr_decode();
    test_free_lr();
    test_ring_overflow();
    printf("vgic-model: list-register and overflow arithmetic passed\n");
    return 0;
}
