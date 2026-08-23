/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleAdmacCore.
 *
 * Three of these tests exist specifically because the corresponding mistakes
 * are silent on real hardware: channel direction by parity, the `1 << (ch/2)`
 * start bit, and the IRQ output index that parameterises every per-channel
 * interrupt register.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleAdmacCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static void test_global_reg_offsets(void)
{
    check(NTASI_ADMAC_REG_TX_START == 0x0000);
    check(NTASI_ADMAC_REG_TX_STOP == 0x0004);
    check(NTASI_ADMAC_REG_RX_START == 0x0008);
    check(NTASI_ADMAC_REG_RX_STOP == 0x000c);
    check(NTASI_ADMAC_REG_IMPRINT == 0x0090);
    check(NTASI_ADMAC_REG_TX_SRAM_SIZE == 0x0094);
    check(NTASI_ADMAC_REG_RX_SRAM_SIZE == 0x0098);

    /* The audio instance uses IRQ output index 1, the AOP instance index 2. */
    check(ntasi_admac_reg_tx_intstate(1) == 0x0034);
    check(ntasi_admac_reg_rx_intstate(1) == 0x0044);
    check(ntasi_admac_reg_global_intstate(1) == 0x0054);
    check(ntasi_admac_reg_tx_intstate(2) == 0x0038);
    check(ntasi_admac_reg_rx_intstate(2) == 0x0048);
    check(ntasi_admac_reg_global_intstate(2) == 0x0058);
    /* Index 0 exists but is wired to nothing on either T6020 instance. */
    check(ntasi_admac_reg_tx_intstate(0) == 0x0030);
}

static void test_channel_reg_offsets(void)
{
    check(ntasi_admac_reg_chan_ctl(0) == 0x8000);
    check(ntasi_admac_reg_chan_ctl(1) == 0x8200);
    check(ntasi_admac_reg_chan_ctl(15) == 0x8000 + 15 * 0x200);

    check(ntasi_admac_reg_bus_width(0) == 0x8040);
    check(ntasi_admac_reg_chan_sram_carveout(0) == 0x8050);
    check(ntasi_admac_reg_chan_fifoctl(0) == 0x8054);
    check(ntasi_admac_reg_residue(0) == 0x8064);
    check(ntasi_admac_reg_desc_ring(0) == 0x8070);
    check(ntasi_admac_reg_report_ring(0) == 0x8074);

    check(ntasi_admac_reg_bus_width(4) == 0x8040 + 4 * 0x200);
    check(ntasi_admac_reg_desc_ring(11) == 0x8070 + 11 * 0x200);

    /* The whole per-channel region for 16 channels must fit the 0x34000 window. */
    check(ntasi_admac_reg_report_ring(15) < NTASI_ADMAC_T6020_WINDOW);
}

static void test_irq_index_parameterises_channel_regs(void)
{
    /* This is the silent-failure trap: same channel, different index. */
    check(ntasi_admac_reg_chan_intstatus(0, 0) == 0x8010);
    check(ntasi_admac_reg_chan_intstatus(0, 1) == 0x8014);
    check(ntasi_admac_reg_chan_intstatus(0, 2) == 0x8018);
    check(ntasi_admac_reg_chan_intstatus(0, 3) == 0x801c);
    check(ntasi_admac_reg_chan_intmask(0, 1) == 0x8024);
    check(ntasi_admac_reg_chan_intmask(0, 2) == 0x8028);

    check(ntasi_admac_reg_chan_intstatus(4, 1) == 0x8010 + 4 * 0x200 + 4);
    check(ntasi_admac_reg_chan_intmask(11, 1) == 0x8020 + 11 * 0x200 + 4);

    /* The four indices must never alias. */
    {
        unsigned int i, j;
        for (i = 0; i < NTASI_ADMAC_IRQ_NOUTPUTS; i++)
            for (j = i + 1; j < NTASI_ADMAC_IRQ_NOUTPUTS; j++)
                check(ntasi_admac_reg_chan_intstatus(0, i) !=
                      ntasi_admac_reg_chan_intstatus(0, j));
    }
}

static void test_desc_window_split_addressing(void)
{
    /* TX channels land in the 0x10000 page, RX channels in 0x14000. */
    check(ntasi_admac_reg_desc_write(0) == 0x10000);
    check(ntasi_admac_reg_desc_write(1) == 0x14000);
    check(ntasi_admac_reg_desc_write(2) == 0x10004);
    check(ntasi_admac_reg_desc_write(3) == 0x14004);
    check(ntasi_admac_reg_desc_write(4) == 0x10008);
    check(ntasi_admac_reg_desc_write(11) == 0x14014);

    check(ntasi_admac_reg_report_read(0) == 0x10100);
    check(ntasi_admac_reg_report_read(1) == 0x14100);
    check(ntasi_admac_reg_report_read(11) == 0x14114);

    /* Every channel gets a distinct descriptor window address. */
    {
        unsigned int i, j;
        for (i = 0; i < NTASI_ADMAC_T6020_CHANNELS; i++)
            for (j = i + 1; j < NTASI_ADMAC_T6020_CHANNELS; j++)
                check(ntasi_admac_reg_desc_write(i) != ntasi_admac_reg_desc_write(j));
    }
}

static void test_direction_is_parity(void)
{
    unsigned int i;

    for (i = 0; i < NTASI_ADMAC_T6020_CHANNELS; i++) {
        if (i % 2 == 0) {
            check(ntasi_admac_chan_direction(i) == NTASI_ADMAC_MEM_TO_DEV);
            check(ntasi_admac_reg_start_for(i) == NTASI_ADMAC_REG_TX_START);
            check(ntasi_admac_reg_stop_for(i) == NTASI_ADMAC_REG_TX_STOP);
        } else {
            check(ntasi_admac_chan_direction(i) == NTASI_ADMAC_DEV_TO_MEM);
            check(ntasi_admac_reg_start_for(i) == NTASI_ADMAC_REG_RX_START);
            check(ntasi_admac_reg_stop_for(i) == NTASI_ADMAC_REG_RX_STOP);
        }
    }
}

static void test_start_bit_is_pair_index(void)
{
    /* `1 << (ch/2)`, NOT `1 << ch`: TX and RX share a bit index. */
    check(ntasi_admac_start_stop_bit(0) == 0x1);
    check(ntasi_admac_start_stop_bit(1) == 0x1);
    check(ntasi_admac_start_stop_bit(2) == 0x2);
    check(ntasi_admac_start_stop_bit(3) == 0x2);
    check(ntasi_admac_start_stop_bit(4) == 0x4);
    check(ntasi_admac_start_stop_bit(11) == 0x20);
    check(ntasi_admac_start_stop_bit(15) == 0x80);

    /* A channel pair shares the bit but differs in register. */
    check(ntasi_admac_start_stop_bit(4) == ntasi_admac_start_stop_bit(5));
    check(ntasi_admac_reg_start_for(4) != ntasi_admac_reg_start_for(5));
}

static void test_mca_channel_mapping(void)
{
    /* dma-names order: tx0a rx0a tx0b rx0b tx1a ... */
    check(ntasi_admac_mca_channel(0, false, false) == 0);  /* tx0a */
    check(ntasi_admac_mca_channel(0, false, true) == 1);   /* rx0a */
    check(ntasi_admac_mca_channel(0, true, false) == 2);   /* tx0b */
    check(ntasi_admac_mca_channel(0, true, true) == 3);    /* rx0b */
    check(ntasi_admac_mca_channel(1, false, false) == 4);  /* tx1a */
    check(ntasi_admac_mca_channel(2, true, true) == 11);   /* rx2b */
    check(ntasi_admac_mca_channel(3, true, true) == 15);   /* rx3b */

    /* Asahi's USE_RXB_FOR_CAPTURE choice: playback TXA, capture RXB. */
    check(ntasi_admac_mca_playback_channel(0) == 0);  /* speakers left */
    check(ntasi_admac_mca_playback_channel(1) == 4);  /* speakers right */
    check(ntasi_admac_mca_playback_channel(2) == 8);  /* jack out */
    check(ntasi_admac_mca_capture_channel(2) == 11);  /* jack/headset mic in */

    /* Playback channels must be even (TX) and capture odd (RX). */
    {
        unsigned int c;
        for (c = 0; c < 4u; c++) {
            check(ntasi_admac_chan_direction(ntasi_admac_mca_playback_channel(c)) ==
                  NTASI_ADMAC_MEM_TO_DEV);
            check(ntasi_admac_chan_direction(ntasi_admac_mca_capture_channel(c)) ==
                  NTASI_ADMAC_DEV_TO_MEM);
            check(ntasi_admac_mca_playback_channel(c) < NTASI_ADMAC_T6020_CHANNELS);
            check(ntasi_admac_mca_capture_channel(c) < NTASI_ADMAC_T6020_CHANNELS);
        }
    }
}

static void test_bus_width(void)
{
    uint32_t v;

    check(ntasi_admac_bus_width_value(4, 4, &v) == NTASI_ADMAC_OK);
    check(v == (NTASI_ADMAC_BUS_WIDTH_32BIT | NTASI_ADMAC_BUS_WIDTH_FRAME_4_WORDS));
    check(ntasi_admac_bus_width_value(2, 2, &v) == NTASI_ADMAC_OK);
    check(v == (NTASI_ADMAC_BUS_WIDTH_16BIT | NTASI_ADMAC_BUS_WIDTH_FRAME_2_WORDS));
    check(ntasi_admac_bus_width_value(1, 0, &v) == NTASI_ADMAC_OK);
    check(v == NTASI_ADMAC_BUS_WIDTH_8BIT);
    /* frame_words 0 and 1 are the same "no frame size" case. */
    check(ntasi_admac_bus_width_value(4, 1, &v) == NTASI_ADMAC_OK);
    check(v == NTASI_ADMAC_BUS_WIDTH_32BIT);

    check(ntasi_admac_bus_width_value(3, 2, &v) == NTASI_ADMAC_ERR_WIDTH);
    check(ntasi_admac_bus_width_value(8, 2, &v) == NTASI_ADMAC_ERR_WIDTH);
    check(ntasi_admac_bus_width_value(4, 3, &v) == NTASI_ADMAC_ERR_FRAME);
    check(ntasi_admac_bus_width_value(4, 8, &v) == NTASI_ADMAC_ERR_FRAME);
    check(ntasi_admac_bus_width_value(4, 4, NULL) == NTASI_ADMAC_ERR_ARGUMENT);
}

static void test_fifoctl(void)
{
    uint32_t v;

    /* LIMIT = 0x30 * wordsize, THRESHOLD = 0x18 * wordsize. */
    check(ntasi_admac_fifoctl_value(4, &v) == NTASI_ADMAC_OK);
    check(((v & NTASI_ADMAC_FIFOCTL_LIMIT_MASK) >> NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT) ==
          0x30 * 4);
    check((v & NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK) == 0x18 * 4);

    check(ntasi_admac_fifoctl_value(2, &v) == NTASI_ADMAC_OK);
    check(((v & NTASI_ADMAC_FIFOCTL_LIMIT_MASK) >> NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT) ==
          0x60);
    check((v & NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK) == 0x30);

    /* Threshold must always be below the limit, or the FIFO never triggers. */
    {
        unsigned int ws[3] = { 1, 2, 4 };
        unsigned int i;
        for (i = 0; i < 3; i++) {
            uint32_t limit, threshold;
            check(ntasi_admac_fifoctl_value(ws[i], &v) == NTASI_ADMAC_OK);
            limit = (v & NTASI_ADMAC_FIFOCTL_LIMIT_MASK) >> NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT;
            threshold = v & NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK;
            check(threshold < limit);
        }
    }

    check(ntasi_admac_fifoctl_value(3, &v) == NTASI_ADMAC_ERR_WIDTH);
    check(ntasi_admac_fifoctl_value(4, NULL) == NTASI_ADMAC_ERR_ARGUMENT);
}

static void test_sram_carveout(void)
{
    uint32_t allocated = 0;
    uint32_t c0 = 0, c1 = 0, c2 = 0;

    /* A 32 KiB SRAM gives 16 blocks of 2 KiB. */
    check(ntasi_admac_alloc_carveout(0x8000, &allocated, &c0) == NTASI_ADMAC_OK);
    check((c0 & NTASI_ADMAC_CARVEOUT_BASE_MASK) == 0);
    check(((c0 & NTASI_ADMAC_CARVEOUT_SIZE_MASK) >> NTASI_ADMAC_CARVEOUT_SIZE_SHIFT) ==
          NTASI_ADMAC_SRAM_BLOCK);
    check(allocated == 0x1);

    check(ntasi_admac_alloc_carveout(0x8000, &allocated, &c1) == NTASI_ADMAC_OK);
    check((c1 & NTASI_ADMAC_CARVEOUT_BASE_MASK) == NTASI_ADMAC_SRAM_BLOCK);
    check(allocated == 0x3);

    /* Freeing the first block makes it available again, and reallocation
     * returns exactly that block. */
    ntasi_admac_free_carveout(c0, &allocated);
    check(allocated == 0x2);
    check(ntasi_admac_alloc_carveout(0x8000, &allocated, &c2) == NTASI_ADMAC_OK);
    check(c2 == c0);

    /* Exhaustion is reported, not wrapped. */
    {
        uint32_t small = 0;
        uint32_t v;
        check(ntasi_admac_alloc_carveout(NTASI_ADMAC_SRAM_BLOCK, &small, &v) ==
              NTASI_ADMAC_OK);
        check(ntasi_admac_alloc_carveout(NTASI_ADMAC_SRAM_BLOCK, &small, &v) ==
              NTASI_ADMAC_ERR_NO_SRAM);
        /* A zero-size SRAM (unpowered block?) yields no carveout at all. */
        small = 0;
        check(ntasi_admac_alloc_carveout(0, &small, &v) == NTASI_ADMAC_ERR_NO_SRAM);
    }

    check(ntasi_admac_alloc_carveout(0x8000, NULL, &c0) == NTASI_ADMAC_ERR_ARGUMENT);
}

static void test_ring_occupied(void)
{
    bool ok;

    /* Empty. */
    check(ntasi_admac_ring_occupied(NTASI_ADMAC_RING_EMPTY, &ok) == 0 && ok);
    /* Full. */
    check(ntasi_admac_ring_occupied(NTASI_ADMAC_RING_FULL, &ok) == 4 && ok);
    /* write 2, read 0 -> 2 occupied. */
    check(ntasi_admac_ring_occupied(2u | (0u << 4), &ok) == 2 && ok);
    /* write 0, read 2 -> wraps to 2. */
    check(ntasi_admac_ring_occupied(0u | (2u << 4), &ok) == 2 && ok);
    /* write 1, read 3 -> (1 + 4 - 3) % 4 == 2. */
    check(ntasi_admac_ring_occupied(1u | (3u << 4), &ok) == 2 && ok);
    /* Equal slots with neither FULL nor EMPTY is self-contradictory. */
    check(ntasi_admac_ring_occupied(0, &ok) == 0 && !ok);
    check(ntasi_admac_ring_occupied(3u | (3u << 4), &ok) == 0 && !ok);
    /* NULL consistency pointer is allowed. */
    check(ntasi_admac_ring_occupied(NTASI_ADMAC_RING_FULL, NULL) == 4);
}

static void test_cyclic_descriptors(void)
{
    uint64_t addr = 0, pos = 0;
    const uint64_t base = 0x30000; /* an IOVA, not a physical address */
    const uint64_t len = 0x4000;
    const uint64_t period = 0x1000;
    unsigned int i;

    /* Walk a full cycle and check the addresses and the 2*buf_len modulus. */
    for (i = 0; i < 8; i++) {
        check(ntasi_admac_cyclic_next_desc(base, len, period, pos, &addr, &pos) ==
              NTASI_ADMAC_OK);
        check(addr == base + ((i % 4) * period));
        check(addr + period <= base + len);
    }
    /* After 8 periods of 0x1000 over a 0x4000 buffer, pos returns to 0. */
    check(pos == 0);

    /* A period that would overrun the buffer is refused, not warned about. */
    check(ntasi_admac_cyclic_next_desc(base, len, len + 1, 0, &addr, &pos) ==
          NTASI_ADMAC_ERR_ARGUMENT);
    check(ntasi_admac_cyclic_next_desc(base, 0, period, 0, &addr, &pos) ==
          NTASI_ADMAC_ERR_ARGUMENT);
    check(ntasi_admac_cyclic_next_desc(base, len, 0, 0, &addr, &pos) ==
          NTASI_ADMAC_ERR_ARGUMENT);
    /* A non-multiple period whose last chunk would straddle the end. */
    check(ntasi_admac_cyclic_next_desc(base, 0x3000, 0x2000, 0x2000, &addr, &pos) ==
          NTASI_ADMAC_ERR_RANGE);
}

static void test_desc_words(void)
{
    uint32_t w[4];

    ntasi_admac_desc_words(0x0000001234567890ull, 0x1000, NTASI_ADMAC_FLAG_DESC_NOTIFY, w);
    check(w[0] == 0x34567890u);
    check(w[1] == 0x00000012u);
    check(w[2] == 0x1000u);
    check(w[3] == NTASI_ADMAC_FLAG_DESC_NOTIFY);
    check(NTASI_ADMAC_FLAG_DESC_NOTIFY == (1u << 16));

    /* A 42-bit IOVA (this silicon's pa_width) splits correctly. */
    ntasi_admac_desc_words(0x3ffffffffffull, 0x400, 0, w);
    check(w[0] == 0xffffffffu);
    check(w[1] == 0x3ffu);
}

static void test_intstate_channel_decode(void)
{
    /* TX state bit n -> channel 2n; RX state bit n -> channel 2n+1. */
    check(ntasi_admac_tx_intstate_channel(0) == 0);
    check(ntasi_admac_tx_intstate_channel(2) == 4);
    check(ntasi_admac_tx_intstate_channel(5) == 10);
    check(ntasi_admac_rx_intstate_channel(0) == 1);
    check(ntasi_admac_rx_intstate_channel(5) == 11);

    /* Decoding must agree with the direction rule. */
    {
        unsigned int b;
        for (b = 0; b < 8; b++) {
            check(ntasi_admac_chan_direction(ntasi_admac_tx_intstate_channel(b)) ==
                  NTASI_ADMAC_MEM_TO_DEV);
            check(ntasi_admac_chan_direction(ntasi_admac_rx_intstate_channel(b)) ==
                  NTASI_ADMAC_DEV_TO_MEM);
        }
    }
}

static void test_residue_double_read(void)
{
    uint32_t ring_two = 2u | (0u << 4);   /* 2 occupied */
    uint32_t ring_three = 3u | (0u << 4); /* 3 occupied */

    /* Stable read: use the second sample. */
    check(ntasi_admac_residue_nreports(ring_two, 500, ring_two, 400) == 2);
    /* residue2 > residue1 means a descriptor loaded in between: ring1 + 1. */
    check(ntasi_admac_residue_nreports(ring_two, 400, ring_three, 500) == 3);
    check(ntasi_admac_residue_nreports(ring_three, 100, ring_three, 900) == 4);
}

int main(void)
{
    test_global_reg_offsets();
    test_channel_reg_offsets();
    test_irq_index_parameterises_channel_regs();
    test_desc_window_split_addressing();
    test_direction_is_parity();
    test_start_bit_is_pair_index();
    test_mca_channel_mapping();
    test_bus_width();
    test_fifoctl();
    test_sram_carveout();
    test_ring_occupied();
    test_cyclic_descriptors();
    test_desc_words();
    test_intstate_channel_decode();
    test_residue_double_read();

    if (failures != 0) {
        printf("apple-admac: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-admac: ADMAC register contract passed\n");
    return 0;
}
