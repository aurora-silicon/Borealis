/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleSerialCore.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-serial: FAIL: %s\n", what);
        exit(1);
    }
}

/* Register offsets must match m1n1 uart_regs.h exactly. */
static void test_offsets(void)
{
    check(APPLE_SERIAL_REG_ULCON == 0x000, "ULCON");
    check(APPLE_SERIAL_REG_UCON == 0x004, "UCON");
    check(APPLE_SERIAL_REG_UFCON == 0x008, "UFCON");
    check(APPLE_SERIAL_REG_UTRSTAT == 0x010, "UTRSTAT");
    check(APPLE_SERIAL_REG_UERSTAT == 0x014, "UERSTAT");
    check(APPLE_SERIAL_REG_UFSTAT == 0x018, "UFSTAT");
    check(APPLE_SERIAL_REG_UTXH == 0x020, "UTXH");
    check(APPLE_SERIAL_REG_URXH == 0x024, "URXH");
    check(APPLE_SERIAL_REG_UBRDIV == 0x028, "UBRDIV");
    check(APPLE_SERIAL_REG_UFRACVAL == 0x02c, "UFRACVAL");
    check(APPLE_SERIAL_MMIO_LENGTH == 0x1000u, "MMIO length matches DSDT _CRS");
}

static void test_baud(void)
{
    const uint32_t clk = APPLE_SERIAL_CLOCK_HZ; /* 24 MHz */

    /* Values hand-computed from m1n1's ((clk/baud + 7)/16) - 1; cross-check
     * against AppleUartSerialPortLib's identical formula. */
    check(apple_serial_ubrdiv(clk, 115200) == 12, "ubrdiv 115200");
    check(apple_serial_ubrdiv(clk, 9600) == 155, "ubrdiv 9600");
    check(apple_serial_ubrdiv(clk, 750000) == 1, "ubrdiv 750000");
    /* Apple's default debug console baud: 1.5 Mbaud -> divider 0. */
    check(apple_serial_ubrdiv(clk, 1500000) == 0, "ubrdiv 1500000");
    check(apple_serial_ubrdiv(clk, 57600) == 25, "ubrdiv 57600");

    /* Realized baud round-trips within one FIFO step of the request. */
    check(apple_serial_realized_baud(clk, 0) == 1500000, "realized @0 = 1.5M");
    check(apple_serial_realized_baud(clk, 1) == 750000, "realized @1 = 750k");
    check(apple_serial_realized_baud(clk, 12) == 115384, "realized @12 ~ 115200");

    /* Fail-closed / clamp behavior. */
    check(apple_serial_ubrdiv(clk, 0) == UINT32_MAX, "baud 0 -> fail-closed");
    /* Faster than clk/16 would underflow the unsigned divider: clamp to 0. */
    check(apple_serial_ubrdiv(clk, 3000000) == 0, "baud 3M clamps to 0");

    /*
     * Round trip a spread of common rates through both directions. Above
     * ~115200 the integer UBRDIV step becomes a large fraction of the
     * requested rate (e.g. at 230400 the only two representable dividers
     * realize 250000 or 187500 -- an inherent property of this divider
     * formula, not a bug), so the 5% tolerance only applies to the
     * standard-or-slower rates where the divisor has enough resolution.
     */
    {
        static const uint32_t rates[] = {
            300, 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200
        };
        size_t i;

        for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
            uint32_t div = apple_serial_ubrdiv(clk, rates[i]);
            uint32_t realized;

            check(div != UINT32_MAX, "nonzero baud never fails closed");
            realized = apple_serial_realized_baud(clk, div);
            {
                long long delta = (long long)realized - (long long)rates[i];

                if (delta < 0)
                    delta = -delta;
                check(delta * 20 <= (long long)rates[i],
                      "realized baud within 5% of requested");
            }
        }

        /* 230400 is a real, commonly-requested rate: pin its exact
         * (coarse) divider/realized-rate pair instead of a percentage. */
        check(apple_serial_ubrdiv(clk, 230400) == 5, "ubrdiv 230400");
        check(apple_serial_realized_baud(clk, 5) == 250000,
              "230400 realizes to the nearest representable rate, 250000");
    }
}

static void test_status(void)
{
    uint32_t s;

    /* TXBE=bit1, TXE=bit2, RXD=bit0. */
    check(apple_serial_tx_ready(APPLE_SERIAL_UTRSTAT_TXBE), "tx_ready TXBE");
    check(!apple_serial_tx_ready(0), "tx not ready when clear");
    check(apple_serial_tx_idle(APPLE_SERIAL_UTRSTAT_TXE), "tx_idle TXE");
    check(!apple_serial_tx_idle(APPLE_SERIAL_UTRSTAT_TXBE), "TXBE is not TXE");
    check(apple_serial_rx_ready(APPLE_SERIAL_UTRSTAT_RXD), "rx_ready RXD");
    check(!apple_serial_rx_ready(0x06), "rx not ready when only tx bits set");

    /* Combined snapshot: buffer empty + fully drained, nothing to read. */
    s = APPLE_SERIAL_UTRSTAT_TXBE | APPLE_SERIAL_UTRSTAT_TXE;
    check(apple_serial_tx_ready(s) && apple_serial_tx_idle(s) &&
          !apple_serial_rx_ready(s), "drained-idle snapshot");
}

static void test_fifo_counts(void)
{
    check(apple_serial_tx_fifo_count(0x00) == 0, "tx cnt 0");
    check(apple_serial_rx_fifo_count(0x00) == 0, "rx cnt 0");
    check(apple_serial_rx_fifo_count(0x0f) == 15, "rx cnt 15");
    check(apple_serial_tx_fifo_count(0xf0) == 15, "tx cnt 15");
    check(apple_serial_tx_fifo_count(0x35) == 3, "tx cnt from 0x35");
    check(apple_serial_rx_fifo_count(0x35) == 5, "rx cnt from 0x35");
    /* FULL bits (8,9) must not bleed into the 4-bit counts. */
    check(apple_serial_tx_fifo_count(0x2ff) == 15, "tx cnt ignores full bit");
    check(apple_serial_rx_fifo_count(0x1ff) == 15, "rx cnt ignores full bit");
}

static void test_ucon(void)
{
    uint32_t off = apple_serial_build_ucon(false);
    uint32_t on = apple_serial_build_ucon(true);

    check(off == 0u, "poll-only UCON is all zero (mode-off, no thresh/timeout)");
    check((on & (APPLE_SERIAL_UCON_RXMODE_MASK << APPLE_SERIAL_UCON_RXMODE_SHIFT)) ==
          APPLE_SERIAL_UCON_MODE_IRQ, "rx-irq UCON sets RXMODE=IRQ");
    check((on & (APPLE_SERIAL_UCON_TXMODE_MASK << APPLE_SERIAL_UCON_TXMODE_SHIFT)) ==
          (APPLE_SERIAL_UCON_MODE_OFF << APPLE_SERIAL_UCON_TXMODE_SHIFT),
          "TX stays poll mode even with RX interrupts enabled");
    check((on & APPLE_SERIAL_UCON_RXTHRESH_ENA) != 0, "rx-irq UCON sets RXTHRESH_ENA");
    check((on & APPLE_SERIAL_UCON_RXTO_ENA) != 0, "rx-irq UCON sets RXTO_ENA");
    /* Settled against Asahi Linux apple_s5l_serial_startup(): this bit was
     * missing from the m1n1-only version of this driver. */
    check((on & APPLE_SERIAL_UCON_RXTO_LEGACY_ENA) != 0,
          "rx-irq UCON sets RXTO_LEGACY_ENA (Linux ground truth)");
    check((on & APPLE_SERIAL_UCON_TXTHRESH_ENA) == 0, "rx-irq UCON leaves TXTHRESH_ENA clear");

    /* Disabling RX interrupts must clear all three RX enables, matching
     * Linux's s3c24xx_serial_stop_rx() for TYPE_APPLE_S5L. */
    check((off & (APPLE_SERIAL_UCON_RXTHRESH_ENA | APPLE_SERIAL_UCON_RXTO_ENA |
                  APPLE_SERIAL_UCON_RXTO_LEGACY_ENA)) == 0,
          "rx-irq-disabled UCON clears all three RX enables");
}

static void test_irq_ack(void)
{
    /* RXTHRESH-only pending must still ack the WHOLE RX group (Linux
     * apple_serial_handle_irq() clears RXTHRESH|RXTO|RXTO_LEGACY together
     * whenever any one of the three is observed pending -- not
     * bit-by-bit). */
    {
        uint32_t utrstat = APPLE_SERIAL_UTRSTAT_RXD | APPLE_SERIAL_UTRSTAT_RXTHRESH;
        uint32_t pending = apple_serial_irq_status(utrstat);
        uint32_t clear = apple_serial_irq_clear_value(pending);

        check(pending == APPLE_SERIAL_UTRSTAT_RXTHRESH,
              "irq_status reports only the bit(s) actually set");
        check(clear == APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK,
              "clear value acks the whole RX group from RXTHRESH alone");
    }
    /* Same for RXTO_LEGACY alone -- the bit this driver was missing. */
    {
        uint32_t pending = apple_serial_irq_status(APPLE_SERIAL_UTRSTAT_RXTO_LEGACY);

        check(apple_serial_irq_clear_value(pending) ==
              APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK,
              "clear value acks the whole RX group from RXTO_LEGACY alone");
    }
    /* TXTHRESH acks independently of the RX group. */
    {
        uint32_t pending = apple_serial_irq_status(APPLE_SERIAL_UTRSTAT_TXTHRESH);

        check(pending == APPLE_SERIAL_UTRSTAT_TXTHRESH, "TXTHRESH pending alone");
        check(apple_serial_irq_clear_value(pending) == APPLE_SERIAL_UTRSTAT_TX_GROUP_MASK,
              "clear value acks only the TX group, not the RX group");
    }
    /* Both groups pending together ack both groups together. */
    {
        uint32_t utrstat = APPLE_SERIAL_UTRSTAT_RXTO | APPLE_SERIAL_UTRSTAT_TXTHRESH;
        uint32_t pending = apple_serial_irq_status(utrstat);

        check(apple_serial_irq_clear_value(pending) ==
              (APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK | APPLE_SERIAL_UTRSTAT_TX_GROUP_MASK),
              "both groups pending acks both groups together");
    }
    check(apple_serial_irq_status(APPLE_SERIAL_UTRSTAT_RXD | APPLE_SERIAL_UTRSTAT_TXBE) == 0,
          "no pending irq when only live status bits are set (spurious guard)");
    check(apple_serial_irq_clear_value(0xffffffffu) ==
          APPLE_SERIAL_UTRSTAT_IRQ_CLEAR_MASK,
          "clear value never leaks bits outside the documented W1C mask");
    check(APPLE_SERIAL_UTRSTAT_ALL_FLAGS == 0x3f8u,
          "ALL_FLAGS matches Linux's GENMASK(9,3) startup/shutdown clear");
}

static void test_uerstat(void)
{
    check(apple_serial_uerstat_overrun(APPLE_SERIAL_UERSTAT_OVERRUN), "overrun bit0");
    check(!apple_serial_uerstat_overrun(0), "no overrun when clear");
    check(apple_serial_uerstat_frame(APPLE_SERIAL_UERSTAT_FRAME), "frame bit2");
    check(!apple_serial_uerstat_frame(APPLE_SERIAL_UERSTAT_OVERRUN), "overrun is not frame");
    check(apple_serial_uerstat_break(APPLE_SERIAL_UERSTAT_BREAK), "break bit3");
    check(!apple_serial_uerstat_break(APPLE_SERIAL_UERSTAT_FRAME), "frame is not break");

    /* Combined snapshot: all three set (e.g. a break with a stale frame
     * error latched) decodes each bit independently. */
    {
        uint32_t uerstat = APPLE_SERIAL_UERSTAT_OVERRUN | APPLE_SERIAL_UERSTAT_FRAME |
            APPLE_SERIAL_UERSTAT_BREAK;

        check(apple_serial_uerstat_overrun(uerstat) &&
              apple_serial_uerstat_frame(uerstat) &&
              apple_serial_uerstat_break(uerstat),
              "all three UERSTAT error bits decode independently");
    }
}

static void test_pending_read_fsm(void)
{
    apple_serial_pending_read_t pr;

    /* Basic arm/take round trip. */
    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "arm succeeds when idle");
    check(apple_serial_pending_read_take(&pr), "take succeeds once armed");
    check(!apple_serial_pending_read_take(&pr), "second take on idle state fails");

    /* A second concurrent read must be rejected (STATUS_DEVICE_BUSY in the
     * real driver) while one is already outstanding. */
    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "first arm succeeds");
    check(!apple_serial_pending_read_arm(&pr), "second arm fails while armed");
    check(apple_serial_pending_read_take(&pr), "the outstanding one can still be taken");

    /* After a take, a fresh read can be armed again (e.g. the next
     * EvtIoRead call). */
    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "arm 1");
    check(apple_serial_pending_read_take(&pr), "take 1");
    check(apple_serial_pending_read_arm(&pr), "arm 2 after take succeeds");
    check(apple_serial_pending_read_take(&pr), "take 2");

    /*
     * The exact race this exists to cover: D0Exit and a data-arrival path
     * (DPC or the poll timer) racing to complete the same pending read.
     * Whichever calls take() first must win; the other must be a no-op so
     * the request is never completed/freed twice. Model both orderings.
     */
    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "arm before D0Exit race");
    check(apple_serial_pending_read_take(&pr),
          "D0Exit wins the race and takes ownership (STATUS_DEVICE_NOT_READY)");
    check(!apple_serial_pending_read_take(&pr),
          "DPC arriving after D0Exit already won must be a no-op");

    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "arm before DPC race");
    check(apple_serial_pending_read_take(&pr),
          "DPC wins the race and takes ownership (data delivered)");
    check(!apple_serial_pending_read_take(&pr),
          "D0Exit arriving after the DPC already won must be a no-op");

    /* Same race, cancel vs. total-timeout. */
    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "arm before cancel/timeout race");
    check(apple_serial_pending_read_take(&pr),
          "cancel wins (STATUS_CANCELLED)");
    check(!apple_serial_pending_read_take(&pr),
          "the timeout timer firing after cancel already won must be a no-op");

    apple_serial_pending_read_init(&pr);
    check(apple_serial_pending_read_arm(&pr), "arm before timeout/cancel race");
    check(apple_serial_pending_read_take(&pr),
          "timeout wins (STATUS_SUCCESS with whatever arrived, possibly 0)");
    check(!apple_serial_pending_read_take(&pr),
          "a cancel arriving after the timeout already won must be a no-op");

    /* A stray completion attempt with nothing ever armed (e.g. an ISR/poll
     * firing when no read is pending) must be a no-op, not a crash. */
    apple_serial_pending_read_init(&pr);
    check(!apple_serial_pending_read_take(&pr), "take on a never-armed FSM is a no-op");
}

static void test_line_control(void)
{
    check(apple_serial_line_control_supported(8, 0, 0), "8-N-1 is supported");
    check(!apple_serial_line_control_supported(7, 0, 0), "7 data bits rejected");
    check(!apple_serial_line_control_supported(8, 1, 0), "odd parity rejected");
    check(!apple_serial_line_control_supported(8, 0, 2), "2 stop bits rejected");
}

static void test_handshake(void)
{
    check(apple_serial_handshake_supported(0, 0), "no handshake requested");
    check(apple_serial_handshake_supported(0x01 /* SERIAL_DTR_CONTROL */, 0),
          "software DTR-control (no handshake) is fine");
    check(apple_serial_handshake_supported(0, 0x01 | 0x02 /* auto xmit/recv XON/XOFF */),
          "software XON/XOFF flow control does not need modem lines");
    check(!apple_serial_handshake_supported(0x08 /* CTS_HANDSHAKE */, 0),
          "CTS handshake rejected: no CTS line");
    check(!apple_serial_handshake_supported(0x10 /* DSR_HANDSHAKE */, 0),
          "DSR handshake rejected: no DSR line");
    check(!apple_serial_handshake_supported(0x20 /* DCD_HANDSHAKE */, 0),
          "DCD handshake rejected: no DCD line");
    check(!apple_serial_handshake_supported(0x02 /* DTR_HANDSHAKE */, 0),
          "DTR handshake rejected: no DTR input line");
    check(!apple_serial_handshake_supported(0, 0x80 /* RTS_HANDSHAKE */),
          "RTS handshake rejected: no CTS line to hand-shake against");
    check(!apple_serial_handshake_supported(0, 0xc0 /* TRANSMIT_TOGGLE */),
          "RTS transmit-toggle rejected: still needs real RTS hardware");
}

static void test_ring_basic(void)
{
    uint8_t storage[4];
    apple_serial_ring_t ring;
    uint8_t byte;

    apple_serial_ring_init(&ring, storage, sizeof(storage));
    check(apple_serial_ring_count(&ring) == 0, "fresh ring is empty");
    check(apple_serial_ring_free(&ring) == 4, "fresh ring free == capacity");

    check(apple_serial_ring_push(&ring, 0xAA), "push 1");
    check(apple_serial_ring_push(&ring, 0xBB), "push 2");
    check(apple_serial_ring_count(&ring) == 2, "count after two pushes");
    check(apple_serial_ring_free(&ring) == 2, "free after two pushes");

    check(apple_serial_ring_pop(&ring, &byte), "pop 1");
    check(byte == 0xAA, "FIFO order: pop returns first-pushed byte");
    check(apple_serial_ring_pop(&ring, &byte), "pop 2");
    check(byte == 0xBB, "FIFO order: second pop returns second-pushed byte");
    check(!apple_serial_ring_pop(&ring, &byte), "pop on empty ring fails");
}

static void test_ring_wraparound_and_full(void)
{
    uint8_t storage[3];
    apple_serial_ring_t ring;
    uint8_t byte;
    int i;

    apple_serial_ring_init(&ring, storage, sizeof(storage));
    check(apple_serial_ring_push(&ring, 1), "push a");
    check(apple_serial_ring_push(&ring, 2), "push b");
    check(apple_serial_ring_push(&ring, 3), "push c");
    check(!apple_serial_ring_push(&ring, 4), "push into full ring fails");
    check(apple_serial_ring_count(&ring) == 3, "full ring reports full count");

    check(apple_serial_ring_pop(&ring, &byte) && byte == 1, "pop a");
    /* Head has advanced; push should wrap around to index 0. */
    check(apple_serial_ring_push(&ring, 4), "push d after one pop (wraps)");
    check(apple_serial_ring_count(&ring) == 3, "count after wraparound push");

    for (i = 0; i < 3; i++)
        check(apple_serial_ring_pop(&ring, &byte), "drain wrapped ring");
    check(!apple_serial_ring_pop(&ring, &byte), "drained ring is empty");

    apple_serial_ring_reset(&ring);
    check(apple_serial_ring_count(&ring) == 0, "reset empties the ring");
    check(apple_serial_ring_free(&ring) == 3, "reset restores full free space");
}

static void test_ring_pop_many(void)
{
    uint8_t storage[8];
    apple_serial_ring_t ring;
    uint8_t out[8];
    size_t popped;
    int i;

    apple_serial_ring_init(&ring, storage, sizeof(storage));
    for (i = 0; i < 5; i++)
        check(apple_serial_ring_push(&ring, (uint8_t)(0x10 + i)), "push run");

    popped = apple_serial_ring_pop_many(&ring, out, 3);
    check(popped == 3, "pop_many returns requested count when available");
    check(out[0] == 0x10 && out[1] == 0x11 && out[2] == 0x12,
          "pop_many preserves FIFO order");
    check(apple_serial_ring_count(&ring) == 2, "pop_many drains the ring");

    popped = apple_serial_ring_pop_many(&ring, out, 8);
    check(popped == 2, "pop_many stops at empty rather than reading garbage");
    check(out[0] == 0x13 && out[1] == 0x14, "pop_many drains remainder in order");
}

int main(void)
{
    test_offsets();
    test_baud();
    test_status();
    test_fifo_counts();
    test_ucon();
    test_irq_ack();
    test_line_control();
    test_handshake();
    test_ring_basic();
    test_ring_wraparound_and_full();
    test_ring_pop_many();
    test_uerstat();
    test_pending_read_fsm();
    printf("apple-serial: APPL8900 core contract passed\n");
    return 0;
}
