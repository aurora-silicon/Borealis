/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleUartCore.h"

uint32_t apple_uart_ubrdiv(uint32_t clock_hz, uint32_t baud)
{
    if (baud == 0)
        return UINT32_MAX;
    /* m1n1: ((UART_CLOCK / baudrate + 7) / 16) - 1. The divider register is
     * unsigned; a baud faster than clock/16 would underflow past zero, so clamp
     * to 0 (the fastest the register can express) instead of wrapping. */
    uint32_t div16 = (clock_hz / baud + 7u) / 16u;
    if (div16 == 0u)
        return 0u;
    return div16 - 1u;
}

uint32_t apple_uart_realized_baud(uint32_t clock_hz, uint32_t ubrdiv)
{
    uint32_t denom = 16u * (ubrdiv + 1u);
    if (denom == 0u)
        return 0u;
    return clock_hz / denom;
}

bool apple_uart_tx_ready(uint32_t utrstat)
{
    return (utrstat & APPLE_UART_UTRSTAT_TXBE) != 0u;
}

bool apple_uart_tx_idle(uint32_t utrstat)
{
    return (utrstat & APPLE_UART_UTRSTAT_TXE) != 0u;
}

bool apple_uart_rx_ready(uint32_t utrstat)
{
    return (utrstat & APPLE_UART_UTRSTAT_RXD) != 0u;
}

uint32_t apple_uart_tx_fifo_count(uint32_t ufstat)
{
    return (ufstat >> APPLE_UART_UFSTAT_TXCNT_SHIFT) & APPLE_UART_UFSTAT_TXCNT_MASK;
}

uint32_t apple_uart_rx_fifo_count(uint32_t ufstat)
{
    return (ufstat >> APPLE_UART_UFSTAT_RXCNT_SHIFT) & APPLE_UART_UFSTAT_RXCNT_MASK;
}

bool apple_dockchannel_tx_ready(uint32_t tx_free)
{
    return tx_free != 0u;
}

bool apple_dockchannel_rx_ready(uint32_t rx_count)
{
    return rx_count != 0u;
}

uint8_t apple_dockchannel_rx_byte(uint32_t rx8_word)
{
    return (uint8_t)(rx8_word >> 8);
}
