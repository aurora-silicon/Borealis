/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_UART_H
#define NTASI_APPLE_UART_H

/*
 * Apple UART hardware contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 drivers (repos/m1n1/src/uart.c +
 * uart_regs.h, and dockchannel_uart.c). Contains only register offsets and the
 * pure arithmetic/decoding around them: no MMIO, UEFI, or WDK dependency, so a
 * Windows serial/debug transport and the firmware can share one verified
 * contract. Base addresses come from the T6050 ADT, never a literal here.
 *
 * Two variants:
 *   - s5l:        the Samsung-style debug UART (/arm-io/uartN). Has a baud
 *                 divider; 24 MHz reference clock.
 *   - dockchannel: T6050's actual boot console (/arm-io/dockchannel-uart), a
 *                 FIFO-channel with tx-free / rx-count words and no baud divisor.
 */

#include <stdbool.h>
#include <stdint.h>

/* ---- s5l UART (m1n1 uart_regs.h) ---- */

#define APPLE_UART_CLOCK_HZ 24000000u

enum {
    APPLE_UART_ULCON    = 0x000,
    APPLE_UART_UCON     = 0x004,
    APPLE_UART_UFCON    = 0x008,
    APPLE_UART_UTRSTAT  = 0x010,
    APPLE_UART_UFSTAT   = 0x018,
    APPLE_UART_UTXH     = 0x020,
    APPLE_UART_URXH     = 0x024,
    APPLE_UART_UBRDIV   = 0x028,
    APPLE_UART_UFRACVAL = 0x02c,
};

/* UTRSTAT bits */
#define APPLE_UART_UTRSTAT_RXD      (1u << 0) /* receive data ready */
#define APPLE_UART_UTRSTAT_TXBE     (1u << 1) /* transmit buffer empty */
#define APPLE_UART_UTRSTAT_TXE      (1u << 2) /* transmitter fully empty (flush) */
#define APPLE_UART_UTRSTAT_RXTHRESH (1u << 4)
#define APPLE_UART_UTRSTAT_TXTHRESH (1u << 5)
#define APPLE_UART_UTRSTAT_RXTO     (1u << 9)

/* UFSTAT fields */
#define APPLE_UART_UFSTAT_RXCNT_SHIFT 0u
#define APPLE_UART_UFSTAT_RXCNT_MASK  0xfu
#define APPLE_UART_UFSTAT_TXCNT_SHIFT 4u
#define APPLE_UART_UFSTAT_TXCNT_MASK  0xfu
#define APPLE_UART_UFSTAT_RXFULL      (1u << 8)
#define APPLE_UART_UFSTAT_TXFULL      (1u << 9)

/*
 * Baud divider, mirroring m1n1 uart_setbaud():
 *   UBRDIV = ((UART_CLOCK / baud + 7) / 16) - 1
 * The realized baud is UART_CLOCK / (16 * (UBRDIV + 1)). Returns UINT32_MAX on
 * an invalid (zero) baud so callers fail closed instead of dividing by zero.
 */
uint32_t apple_uart_ubrdiv(uint32_t clock_hz, uint32_t baud);

/* Realized baud for a given divider (inverse of the above, for verification). */
uint32_t apple_uart_realized_baud(uint32_t clock_hz, uint32_t ubrdiv);

/* Status decoders (take a UTRSTAT/UFSTAT snapshot value). */
bool     apple_uart_tx_ready(uint32_t utrstat);   /* room to write a byte */
bool     apple_uart_tx_idle(uint32_t utrstat);    /* fully drained (flush done) */
bool     apple_uart_rx_ready(uint32_t utrstat);   /* a byte is available */
uint32_t apple_uart_tx_fifo_count(uint32_t ufstat);
uint32_t apple_uart_rx_fifo_count(uint32_t ufstat);

/* ---- DockChannel UART (m1n1 dockchannel_uart.c) ---- */

enum {
    APPLE_DOCKCHANNEL_DATA_TX8      = 0x4004,
    APPLE_DOCKCHANNEL_DATA_TX_FREE  = 0x4014,
    APPLE_DOCKCHANNEL_DATA_RX8      = 0x401c,
    APPLE_DOCKCHANNEL_DATA_RX_COUNT = 0x402c,
};

/* TX has room when the TX_FREE word is non-zero. */
bool apple_dockchannel_tx_ready(uint32_t tx_free);
/* RX has a byte when the RX_COUNT word is non-zero. */
bool apple_dockchannel_rx_ready(uint32_t rx_count);
/* The received byte lives in bits [15:8] of the RX8 word (m1n1: >> 8). */
uint8_t apple_dockchannel_rx_byte(uint32_t rx8_word);

#endif
