/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ADMAC_CORE_H
#define NTASI_APPLE_ADMAC_CORE_H

/*
 * Apple ADMAC (Audio DMA Controller) register contract, host-testable seam.
 *
 * Ported from the GPL-2.0 Linux driver drivers/dma/apple-admac.c at Asahi
 * linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd.  Only register
 * numbers, field positions and computed values are reproduced -- see
 * LICENSES.md.
 *
 * Two instances exist on T6020 (t602x-die0.dtsi):
 *   audio  0x39b400000 + 0x34000, 16 channels, IRQ output index 1, AIC 1218,
 *          iommus = <&sio_dart 2>, power ps_sio_adma, reset ps_audio_p
 *   AOP    0x2a6980000 + 0x34000, 16 channels, IRQ output index 2, AIC 631,
 *          iommus = <&aop_dart 10>
 *
 * THREE THINGS ARE EASY TO GET WRONG AND SILENT WHEN WRONG:
 *
 * 1. Channel direction is hardwired by parity: even channels are TX
 *    (memory->device), odd are RX (device->memory).  There is no direction
 *    register.
 * 2. The start/stop bit is `1 << (channel / 2)`, not `1 << channel`, because
 *    TX and RX share a bit index and are distinguished by which register you
 *    write.
 * 3. Every per-channel interrupt register is indexed by the instance's IRQ
 *    *output* index (1 for audio, 2 for AOP).  Using 0 arms a mask nothing
 *    reads, and you see no interrupts with no error anywhere.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- geometry, apple-admac.c:22-28 -------------------------------------- */

#define NTASI_ADMAC_NCHANNELS_MAX 64u
#define NTASI_ADMAC_IRQ_NOUTPUTS  4u
#define NTASI_ADMAC_SRAM_BLOCK    2048u
#define NTASI_ADMAC_RING_DEPTH    4u  /* WRITE_SLOT/READ_SLOT are 2 bits */

/* T6020 instance parameters. */
#define NTASI_ADMAC_T6020_CHANNELS      16u
#define NTASI_ADMAC_T6020_AUDIO_IRQ_IDX 1u
#define NTASI_ADMAC_T6020_AOP_IRQ_IDX   2u
#define NTASI_ADMAC_T6020_WINDOW        0x34000u

/* -- ring/status/flag bits, apple-admac.c:30-40 ------------------------- */

#define NTASI_ADMAC_RING_WRITE_SLOT_MASK  0x00000003u /* GENMASK(1, 0) */
#define NTASI_ADMAC_RING_WRITE_SLOT_SHIFT 0u
#define NTASI_ADMAC_RING_READ_SLOT_MASK   0x00000030u /* GENMASK(5, 4) */
#define NTASI_ADMAC_RING_READ_SLOT_SHIFT  4u
#define NTASI_ADMAC_RING_EMPTY            (1u << 8)
#define NTASI_ADMAC_RING_FULL             (1u << 9)
#define NTASI_ADMAC_RING_ERR              (1u << 10)

#define NTASI_ADMAC_STATUS_DESC_DONE      (1u << 0)
#define NTASI_ADMAC_STATUS_ERR            (1u << 6)

#define NTASI_ADMAC_FLAG_DESC_NOTIFY      (1u << 16)

/* -- global registers, apple-admac.c:42-48, 79-81 ---------------------- */

#define NTASI_ADMAC_REG_TX_START     0x0000u
#define NTASI_ADMAC_REG_TX_STOP      0x0004u
#define NTASI_ADMAC_REG_RX_START     0x0008u
#define NTASI_ADMAC_REG_RX_STOP      0x000Cu
#define NTASI_ADMAC_REG_IMPRINT      0x0090u
#define NTASI_ADMAC_REG_TX_SRAM_SIZE 0x0094u
#define NTASI_ADMAC_REG_RX_SRAM_SIZE 0x0098u

uint32_t ntasi_admac_reg_tx_intstate(uint32_t irq_index);
uint32_t ntasi_admac_reg_rx_intstate(uint32_t irq_index);
uint32_t ntasi_admac_reg_global_intstate(uint32_t irq_index);

/* -- per-channel register offsets, apple-admac.c:50-83 ----------------- */

#define NTASI_ADMAC_CHAN_STRIDE 0x200u
#define NTASI_ADMAC_CHAN_BASE   0x8000u

#define NTASI_ADMAC_CHAN_CTL_RST_RINGS (1u << 0)

#define NTASI_ADMAC_BUS_WIDTH_WORD_SIZE_MASK  0x0000000Fu /* GENMASK(3, 0) */
#define NTASI_ADMAC_BUS_WIDTH_FRAME_SIZE_MASK 0x000000F0u /* GENMASK(7, 4) */
#define NTASI_ADMAC_BUS_WIDTH_8BIT            0x00u
#define NTASI_ADMAC_BUS_WIDTH_16BIT           0x01u
#define NTASI_ADMAC_BUS_WIDTH_32BIT           0x02u
#define NTASI_ADMAC_BUS_WIDTH_FRAME_2_WORDS   0x10u
#define NTASI_ADMAC_BUS_WIDTH_FRAME_4_WORDS   0x20u

#define NTASI_ADMAC_CARVEOUT_BASE_MASK  0x0000FFFFu /* GENMASK(15, 0) */
#define NTASI_ADMAC_CARVEOUT_SIZE_MASK  0xFFFF0000u /* GENMASK(31, 16) */
#define NTASI_ADMAC_CARVEOUT_SIZE_SHIFT 16u

#define NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK  0x0000FFFFu /* GENMASK(15, 0) */
#define NTASI_ADMAC_FIFOCTL_LIMIT_MASK      0xFFFF0000u /* GENMASK(31, 16) */
#define NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT     16u

uint32_t ntasi_admac_reg_chan_ctl(uint32_t ch);
uint32_t ntasi_admac_reg_chan_intstatus(uint32_t ch, uint32_t irq_index);
uint32_t ntasi_admac_reg_chan_intmask(uint32_t ch, uint32_t irq_index);
uint32_t ntasi_admac_reg_bus_width(uint32_t ch);
uint32_t ntasi_admac_reg_chan_sram_carveout(uint32_t ch);
uint32_t ntasi_admac_reg_chan_fifoctl(uint32_t ch);
uint32_t ntasi_admac_reg_residue(uint32_t ch);
uint32_t ntasi_admac_reg_desc_ring(uint32_t ch);
uint32_t ntasi_admac_reg_report_ring(uint32_t ch);

/*
 * The descriptor/report FIFO windows use an unusual split addressing scheme
 * (apple-admac.c:76-77):
 *   REG_DESC_WRITE(ch)  = 0x10000 + (ch / 2) * 4 + (ch & 1) * 0x4000
 *   REG_REPORT_READ(ch) = 0x10100 + (ch / 2) * 4 + (ch & 1) * 0x4000
 * i.e. TX channels live in the 0x10000 page and RX channels in 0x14000.
 */
uint32_t ntasi_admac_reg_desc_write(uint32_t ch);
uint32_t ntasi_admac_reg_report_read(uint32_t ch);

/* -- direction and start/stop ------------------------------------------ */

enum ntasi_admac_direction {
    NTASI_ADMAC_MEM_TO_DEV = 0, /* even channel: playback */
    NTASI_ADMAC_DEV_TO_MEM = 1, /* odd channel: capture */
};

/* apple-admac.c:224-228, "Channel directions are hardwired". */
enum ntasi_admac_direction ntasi_admac_chan_direction(uint32_t ch);

/* apple-admac.c:414/437: `1 << (channo / 2)`. */
uint32_t ntasi_admac_start_stop_bit(uint32_t ch);

/* Which of TX_START/RX_START (or _STOP) applies to `ch`. */
uint32_t ntasi_admac_reg_start_for(uint32_t ch);
uint32_t ntasi_admac_reg_stop_for(uint32_t ch);

/* -- MCA <-> ADMAC channel mapping ------------------------------------- *
 *
 * MCA's dma-names are, in order:
 *   tx0a rx0a tx0b rx0b tx1a rx1a tx1b rx1b tx2a rx2a tx2b rx2b ...
 * (t602x-die0.dtsi:932-935), so the channel index is
 *   4 * cluster + 2 * (unit_b ? 1 : 0) + (is_rx ? 1 : 0)
 *
 * Asahi builds with USE_RXB_FOR_CAPTURE, so playback is TXA and capture is RXB:
 *   playback(cluster) = 4 * cluster
 *   capture(cluster)  = 4 * cluster + 3
 */
uint32_t ntasi_admac_mca_channel(uint32_t cluster, bool unit_b, bool is_rx);
uint32_t ntasi_admac_mca_playback_channel(uint32_t cluster);
uint32_t ntasi_admac_mca_capture_channel(uint32_t cluster);

/* -- computed values --------------------------------------------------- */

enum ntasi_admac_status {
    NTASI_ADMAC_OK = 0,
    NTASI_ADMAC_ERR_ARGUMENT = -1,
    NTASI_ADMAC_ERR_WIDTH = -2,
    NTASI_ADMAC_ERR_FRAME = -3,
    NTASI_ADMAC_ERR_NO_SRAM = -4,
    NTASI_ADMAC_ERR_RANGE = -5,
};

/*
 * BUS_WIDTH value (apple-admac.c:748-786).  `word_bytes` must be 1, 2 or 4;
 * `frame_words` must be 0, 1, 2 or 4 (0 and 1 both mean "no frame size").
 */
int ntasi_admac_bus_width_value(uint32_t word_bytes, uint32_t frame_words, uint32_t *out);

/* FIFOCTL value (apple-admac.c:796-798): LIMIT = 0x30 * wordsize,
 * THRESHOLD = 0x18 * wordsize. */
int ntasi_admac_fifoctl_value(uint32_t word_bytes, uint32_t *out);

/*
 * SRAM carveout allocation (apple-admac.c:150-182).  `sram_size` comes from
 * REG_TX_SRAM_SIZE or REG_RX_SRAM_SIZE, `allocated` is a bitmap of 2 KiB
 * blocks already in use.  On success returns the register value and updates
 * the bitmap.  Returns NTASI_ADMAC_ERR_NO_SRAM when every block is taken.
 */
int ntasi_admac_alloc_carveout(uint32_t sram_size, uint32_t *allocated, uint32_t *out);

/* Release a carveout previously returned by ntasi_admac_alloc_carveout(). */
void ntasi_admac_free_carveout(uint32_t carveout, uint32_t *allocated);

/*
 * Number of occupied descriptor/report ring slots
 * (apple-admac.c:325-340, admac_ring_noccupied_slots).  `*out_consistent`
 * receives false when the register value is self-contradictory: write and read
 * slots equal but neither FULL nor EMPTY set, which Linux WARN_ON()s.
 */
uint32_t ntasi_admac_ring_occupied(uint32_t ringval, bool *out_consistent);

/*
 * Cyclic descriptor address (apple-admac.c:287-307):
 *   addr = buf_addr + (submitted_pos % buf_len)
 * and the position advances by period_len modulo 2 * buf_len.  Returns
 * NTASI_ADMAC_ERR_RANGE if the resulting descriptor would run past buf_end,
 * which is the condition Linux only WARN_ON_ONCE()s.
 */
int ntasi_admac_cyclic_next_desc(uint64_t buf_addr, uint64_t buf_len, uint64_t period_len,
                                 uint64_t submitted_pos, uint64_t *out_addr,
                                 uint64_t *out_next_pos);

/*
 * The four 32-bit words pushed to REG_DESC_WRITE(ch), in order
 * (apple-admac.c:300-303): addr_lo, addr_hi, length, flags.
 */
void ntasi_admac_desc_words(uint64_t addr, uint32_t length, uint32_t flags,
                            uint32_t out[4]);

/*
 * Decode a global TX/RX interrupt state word.  TX state bit n corresponds to
 * channel 2n; RX state bit n corresponds to channel 2n + 1
 * (apple-admac.c's ISR).  Returns the channel number for a set bit index.
 */
uint32_t ntasi_admac_tx_intstate_channel(uint32_t bit);
uint32_t ntasi_admac_rx_intstate_channel(uint32_t bit);

/*
 * Residue double-read protocol (admac_cyclic_read_residue,
 * apple-admac.c:345-405).  Given two consecutive (report_ring, residue)
 * samples, decide how many reports to count:
 *   if residue2 > residue1 a descriptor was loaded between the reads, so use
 *   occupied(ring1) + 1, else occupied(ring2).
 */
uint32_t ntasi_admac_residue_nreports(uint32_t ring1, uint32_t residue1, uint32_t ring2,
                                      uint32_t residue2);

#endif /* NTASI_APPLE_ADMAC_CORE_H */
