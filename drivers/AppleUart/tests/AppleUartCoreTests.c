/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleUartCore.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-uart: FAIL: %s\n", what);
        exit(1);
    }
}

/* Register offsets must match m1n1 uart_regs.h / dockchannel_uart.c exactly. */
static void test_offsets(void)
{
    check(APPLE_UART_ULCON == 0x000, "ULCON");
    check(APPLE_UART_UCON == 0x004, "UCON");
    check(APPLE_UART_UFCON == 0x008, "UFCON");
    check(APPLE_UART_UTRSTAT == 0x010, "UTRSTAT");
    check(APPLE_UART_UFSTAT == 0x018, "UFSTAT");
    check(APPLE_UART_UTXH == 0x020, "UTXH");
    check(APPLE_UART_URXH == 0x024, "URXH");
    check(APPLE_UART_UBRDIV == 0x028, "UBRDIV");
    check(APPLE_UART_UFRACVAL == 0x02c, "UFRACVAL");

    check(APPLE_DOCKCHANNEL_DATA_TX8 == 0x4004, "DATA_TX8");
    check(APPLE_DOCKCHANNEL_DATA_TX_FREE == 0x4014, "DATA_TX_FREE");
    check(APPLE_DOCKCHANNEL_DATA_RX8 == 0x401c, "DATA_RX8");
    check(APPLE_DOCKCHANNEL_DATA_RX_COUNT == 0x402c, "DATA_RX_COUNT");
}

static void test_baud(void)
{
    const uint32_t clk = APPLE_UART_CLOCK_HZ; /* 24 MHz */

    /* Values hand-computed from m1n1's ((clk/baud + 7)/16) - 1. */
    check(apple_uart_ubrdiv(clk, 115200) == 12, "ubrdiv 115200");
    check(apple_uart_ubrdiv(clk, 9600) == 155, "ubrdiv 9600");
    check(apple_uart_ubrdiv(clk, 750000) == 1, "ubrdiv 750000");
    /* Apple's default debug console baud: 1.5 Mbaud -> divider 0. */
    check(apple_uart_ubrdiv(clk, 1500000) == 0, "ubrdiv 1500000");

    /* Realized baud round-trips within one FIFO step of the request. */
    check(apple_uart_realized_baud(clk, 0) == 1500000, "realized @0 = 1.5M");
    check(apple_uart_realized_baud(clk, 1) == 750000, "realized @1 = 750k");
    check(apple_uart_realized_baud(clk, 12) == 115384, "realized @12 ~ 115200");

    /* Fail-closed / clamp behavior. */
    check(apple_uart_ubrdiv(clk, 0) == UINT32_MAX, "baud 0 -> fail-closed");
    /* Faster than clk/16 would underflow the unsigned divider: clamp to 0. */
    check(apple_uart_ubrdiv(clk, 3000000) == 0, "baud 3M clamps to 0");
}

static void test_status(void)
{
    /* TXBE=bit1, TXE=bit2, RXD=bit0. */
    check(apple_uart_tx_ready(APPLE_UART_UTRSTAT_TXBE), "tx_ready TXBE");
    check(!apple_uart_tx_ready(0), "tx not ready when clear");
    check(apple_uart_tx_idle(APPLE_UART_UTRSTAT_TXE), "tx_idle TXE");
    check(!apple_uart_tx_idle(APPLE_UART_UTRSTAT_TXBE), "TXBE is not TXE");
    check(apple_uart_rx_ready(APPLE_UART_UTRSTAT_RXD), "rx_ready RXD");
    check(!apple_uart_rx_ready(0x06), "rx not ready when only tx bits set");

    /* Combined snapshot: buffer empty + fully drained, nothing to read. */
    uint32_t s = APPLE_UART_UTRSTAT_TXBE | APPLE_UART_UTRSTAT_TXE;
    check(apple_uart_tx_ready(s) && apple_uart_tx_idle(s) && !apple_uart_rx_ready(s),
          "drained-idle snapshot");
}

static void test_fifo_counts(void)
{
    check(apple_uart_tx_fifo_count(0x00) == 0, "tx cnt 0");
    check(apple_uart_rx_fifo_count(0x00) == 0, "rx cnt 0");
    check(apple_uart_rx_fifo_count(0x0f) == 15, "rx cnt 15");
    check(apple_uart_tx_fifo_count(0xf0) == 15, "tx cnt 15");
    check(apple_uart_tx_fifo_count(0x35) == 3, "tx cnt from 0x35");
    check(apple_uart_rx_fifo_count(0x35) == 5, "rx cnt from 0x35");
    /* FULL bits (8,9) must not bleed into the 4-bit counts. */
    check(apple_uart_tx_fifo_count(0x2ff) == 15, "tx cnt ignores full bit");
    check(apple_uart_rx_fifo_count(0x1ff) == 15, "rx cnt ignores full bit");
}

static void test_dockchannel(void)
{
    check(!apple_dockchannel_tx_ready(0), "dock tx not ready when free==0");
    check(apple_dockchannel_tx_ready(5), "dock tx ready when free>0");
    check(!apple_dockchannel_rx_ready(0), "dock rx not ready when count==0");
    check(apple_dockchannel_rx_ready(1), "dock rx ready when count>0");
    /* m1n1: received byte is rx8_word >> 8. */
    check(apple_dockchannel_rx_byte(0xABCD) == 0xAB, "dock rx byte hi");
    check(apple_dockchannel_rx_byte(0x1234) == 0x12, "dock rx byte hi 2");
    check(apple_dockchannel_rx_byte(0x0000FF00u) == 0xFF, "dock rx byte 0xFF");
}

int main(void)
{
    test_offsets();
    test_baud();
    test_status();
    test_fifo_counts();
    test_dockchannel();
    printf("apple-uart: s5l + dockchannel contract passed\n");
    return 0;
}
