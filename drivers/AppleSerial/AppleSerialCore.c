/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleSerialCore.h"

uint32_t apple_serial_ubrdiv(uint32_t clock_hz, uint32_t baud)
{
    uint32_t div16;

    if (baud == 0)
        return UINT32_MAX;

    /* m1n1: ((UART_CLOCK / baudrate + 7) / 16) - 1. The divider register is
     * unsigned; a baud faster than clock/16 would underflow past zero, so
     * clamp to 0 (the fastest the register can express) instead. */
    div16 = (clock_hz / baud + 7u) / 16u;
    if (div16 == 0u)
        return 0u;
    return div16 - 1u;
}

uint32_t apple_serial_realized_baud(uint32_t clock_hz, uint32_t ubrdiv)
{
    uint32_t denom = 16u * (ubrdiv + 1u);

    if (denom == 0u)
        return 0u;
    return clock_hz / denom;
}

bool apple_serial_tx_ready(uint32_t utrstat)
{
    return (utrstat & APPLE_SERIAL_UTRSTAT_TXBE) != 0u;
}

bool apple_serial_tx_idle(uint32_t utrstat)
{
    return (utrstat & APPLE_SERIAL_UTRSTAT_TXE) != 0u;
}

bool apple_serial_rx_ready(uint32_t utrstat)
{
    return (utrstat & APPLE_SERIAL_UTRSTAT_RXD) != 0u;
}

uint32_t apple_serial_tx_fifo_count(uint32_t ufstat)
{
    return (ufstat >> APPLE_SERIAL_UFSTAT_TXCNT_SHIFT) &
        APPLE_SERIAL_UFSTAT_TXCNT_MASK;
}

uint32_t apple_serial_rx_fifo_count(uint32_t ufstat)
{
    return (ufstat >> APPLE_SERIAL_UFSTAT_RXCNT_SHIFT) &
        APPLE_SERIAL_UFSTAT_RXCNT_MASK;
}

uint32_t apple_serial_build_ucon(bool rx_interrupt_enable)
{
    uint32_t ucon = (APPLE_SERIAL_UCON_MODE_OFF << APPLE_SERIAL_UCON_TXMODE_SHIFT);

    if (rx_interrupt_enable) {
        /* Asahi Linux apple_s5l_serial_startup(): RXMODE=IRQ plus all
         * three RX status/timeout enables together. */
        ucon |= (APPLE_SERIAL_UCON_MODE_IRQ << APPLE_SERIAL_UCON_RXMODE_SHIFT);
        ucon |= APPLE_SERIAL_UCON_RXTHRESH_ENA;
        ucon |= APPLE_SERIAL_UCON_RXTO_ENA;
        ucon |= APPLE_SERIAL_UCON_RXTO_LEGACY_ENA;
    } else {
        ucon |= (APPLE_SERIAL_UCON_MODE_OFF << APPLE_SERIAL_UCON_RXMODE_SHIFT);
    }
    return ucon;
}

uint32_t apple_serial_irq_status(uint32_t utrstat)
{
    return utrstat & APPLE_SERIAL_UTRSTAT_IRQ_CLEAR_MASK;
}

uint32_t apple_serial_irq_clear_value(uint32_t pending)
{
    uint32_t clear = 0;

    /* Linux apple_serial_handle_irq(): the whole RX group is acknowledged
     * together whenever any RX group bit is pending, not bit-by-bit. */
    if (pending & APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK)
        clear |= APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK;
    if (pending & APPLE_SERIAL_UTRSTAT_TX_GROUP_MASK)
        clear |= APPLE_SERIAL_UTRSTAT_TX_GROUP_MASK;
    return clear;
}

/* NT SERIAL_LINE_CONTROL encodings (ntddser.h), mirrored here only as the
 * numeric constants this function validates against -- no WDK dependency. */
#define APPLE_SERIAL_NT_WORD_LENGTH_8 8u
#define APPLE_SERIAL_NT_NO_PARITY     0u
#define APPLE_SERIAL_NT_STOP_BIT_1    0u

bool apple_serial_line_control_supported(
    uint8_t word_length,
    uint8_t parity,
    uint8_t stop_bits
    )
{
    return word_length == APPLE_SERIAL_NT_WORD_LENGTH_8 &&
        parity == APPLE_SERIAL_NT_NO_PARITY &&
        stop_bits == APPLE_SERIAL_NT_STOP_BIT_1;
}

/* NT SERIAL_HANDFLOW encodings (ntddser.h) that require modem lines this
 * UART does not have. */
#define APPLE_SERIAL_NT_DTR_HANDSHAKE 0x02u
#define APPLE_SERIAL_NT_CTS_HANDSHAKE 0x08u
#define APPLE_SERIAL_NT_DSR_HANDSHAKE 0x10u
#define APPLE_SERIAL_NT_DCD_HANDSHAKE 0x20u
#define APPLE_SERIAL_NT_RTS_MASK      0xc0u
#define APPLE_SERIAL_NT_RTS_HANDSHAKE 0x80u

bool apple_serial_handshake_supported(
    uint32_t control_handshake,
    uint32_t flow_replace
    )
{
    if (control_handshake & (APPLE_SERIAL_NT_DTR_HANDSHAKE |
                             APPLE_SERIAL_NT_CTS_HANDSHAKE |
                             APPLE_SERIAL_NT_DSR_HANDSHAKE |
                             APPLE_SERIAL_NT_DCD_HANDSHAKE))
        return false;
    if ((flow_replace & APPLE_SERIAL_NT_RTS_MASK) == APPLE_SERIAL_NT_RTS_HANDSHAKE ||
        (flow_replace & APPLE_SERIAL_NT_RTS_MASK) == APPLE_SERIAL_NT_RTS_MASK)
        return false;
    return true;
}

void apple_serial_ring_init(apple_serial_ring_t *ring, uint8_t *storage, size_t capacity)
{
    ring->storage = storage;
    ring->capacity = capacity;
    ring->head = 0;
    ring->count = 0;
}

void apple_serial_ring_reset(apple_serial_ring_t *ring)
{
    ring->head = 0;
    ring->count = 0;
}

size_t apple_serial_ring_count(const apple_serial_ring_t *ring)
{
    return ring->count;
}

size_t apple_serial_ring_free(const apple_serial_ring_t *ring)
{
    return ring->capacity - ring->count;
}

bool apple_serial_ring_push(apple_serial_ring_t *ring, uint8_t byte)
{
    size_t tail;

    if (ring->capacity == 0 || ring->count >= ring->capacity)
        return false;

    tail = ring->head + ring->count;
    if (tail >= ring->capacity)
        tail -= ring->capacity;
    ring->storage[tail] = byte;
    ring->count++;
    return true;
}

bool apple_serial_ring_pop(apple_serial_ring_t *ring, uint8_t *out_byte)
{
    if (ring->count == 0)
        return false;

    *out_byte = ring->storage[ring->head];
    ring->head++;
    if (ring->head >= ring->capacity)
        ring->head = 0;
    ring->count--;
    return true;
}

size_t apple_serial_ring_pop_many(apple_serial_ring_t *ring, uint8_t *out, size_t length)
{
    size_t popped = 0;

    while (popped < length) {
        uint8_t byte;

        if (!apple_serial_ring_pop(ring, &byte))
            break;
        out[popped] = byte;
        popped++;
    }
    return popped;
}

bool apple_serial_uerstat_overrun(uint32_t uerstat)
{
    return (uerstat & APPLE_SERIAL_UERSTAT_OVERRUN) != 0u;
}

bool apple_serial_uerstat_frame(uint32_t uerstat)
{
    return (uerstat & APPLE_SERIAL_UERSTAT_FRAME) != 0u;
}

bool apple_serial_uerstat_break(uint32_t uerstat)
{
    return (uerstat & APPLE_SERIAL_UERSTAT_BREAK) != 0u;
}

void apple_serial_pending_read_init(apple_serial_pending_read_t *pending)
{
    pending->armed = false;
}

bool apple_serial_pending_read_arm(apple_serial_pending_read_t *pending)
{
    if (pending->armed)
        return false;
    pending->armed = true;
    return true;
}

bool apple_serial_pending_read_take(apple_serial_pending_read_t *pending)
{
    if (!pending->armed)
        return false;
    pending->armed = false;
    return true;
}
