/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SERIAL_CORE_H
#define NTASI_APPLE_SERIAL_CORE_H

/*
 * Apple/Samsung S5L8900-lineage UART hardware contract, host-testable seam,
 * for ACPI\APPL8900 (\_SB.COM0) -- the Apple Silicon debug/kernel UART that
 * every Apple Silicon Mac firmware publishes.
 *
 * Provenance (register offsets and bit layout), in order of authority:
 *   - Asahi Linux `drivers/tty/serial/samsung_tty.c` + `include/linux/
 *     serial_s3c.h` (GPL-2.0, TYPE_APPLE_S5L / "apple,s5l-uart"). This is a
 *     SHIPPING driver running on real Apple Silicon Macs today -- the
 *     highest-confidence source in this file, and the one that settled
 *     every question the m1n1-only version of this header left open (see
 *     "Settled by Asahi Linux" below). Its device tree
 *     (`arch/arm64/boot/dts/apple/t602x-die0.dtsi`, `serial0@39b200000`)
 *     independently confirms both the MMIO base and the raw interrupt
 *     number 1198 as the real physical AIC line -- see the GSIV note below
 *     for why that does NOT mean 1198 is usable as a Windows GSIV.
 *   - m1n1 `src/uart_regs.h` / `src/uart.c` (MIT): the polled boot console
 *     every Apple Silicon Mac actually runs before an OS loads. Confirms
 *     UTRSTAT/UTXH/URXH/UBRDIV byte-for-byte against Linux.
 *   - Mu `Silicon/Apple/AppleSiliconPkg/Library/AppleUartSerialPortLib/
 *     AppleUartSerialPortLib.c` -- a third, independent implementation of
 *     the same register set, used as a cross-check.
 *   - m1n1 `src/hv_vuart.c` -- the hypervisor's emulation of this register
 *     block for a Windows guest. Superseded by Linux for anything the two
 *     disagree on; kept only for the still-unresolved UFSTAT bit noted
 *     below, which Linux's driver does not read either.
 *
 * Base address (T602x / M2 Pro, `/arm-io/uart0`) is 0x39b200000, confirmed
 * four independent ways (none of which live in this file -- ACPI _CRS
 * supplies it at runtime):
 *   1. Mu `Platform/MacBookProEarly2023Pkg/AcpiTables/DSDT.asl` COM0 _CRS
 *      QWordMemory 0x39b200000..0x39b200fff, Interrupt 1198 (Level,
 *      ActiveHigh, Exclusive).
 *   2. Mu `Platform/MacBookProEarly2023Pkg/AcpiTables/DBG2.aslc`
 *      `FixedPcdGet64(PcdAppleUartBase)`, port subtype 0xA (SAM5250).
 *   3. The live j414s ADT (`arm-io/uart0` node, `reg` property translated
 *      through the parent `/arm-io` `ranges`): base 0x39b200000, length
 *      0x4000 (ACPI maps only the first 0x1000 of that, which comfortably
 *      covers every register below).
 *   4. Asahi Linux `arch/arm64/boot/dts/apple/t602x-die0.dtsi`:
 *      `serial0: serial@39b200000 { reg = <0x3 0x9b200000 0x0 0x4000>;
 *      interrupts = <AIC_IRQ 0 1198 IRQ_TYPE_LEVEL_HIGH>; }` -- same base,
 *      same length, same raw AIC line number as every other source.
 *
 * SAM5250 vs raw-8900 semantics -- SETTLED: Asahi Linux's `s5l_serial_
 * drv_data` uses the plain `S3C2410_UFSTAT_*` field layout (RXCNT[3:0],
 * TXCNT[7:4], RXFULL bit8, TXFULL bit9) verbatim for the Apple S5L variant,
 * with no SAM5250-specific quirk anywhere in the driver. That is a shipping
 * implementation reading this exact hardware correctly. This module's
 * raw-8900 UFSTAT reading was therefore correct, and m1n1 `hv_vuart.c`'s
 * "HACK HACK" question is answered: no SAM5250 semantics are needed. The
 * hypervisor's extra bit on a TXBE-false UFSTAT read remains unmodeled --
 * Linux's real driver never reads or needs it either.
 *
 * GSIV 1198 is NOT proven deliverable to a Windows driver, even though it
 * is definitely the real physical AIC line (Linux uses it directly). Linux
 * can do that because `drivers/irqchip/irq-apple-aic.c` is a native AIC
 * driver with its own IRQ domain -- it never has to satisfy a GICv3-shaped
 * ACPI/PnP interrupt contract. This project's Windows HAL extension
 * (`HalExtAppleInterruptController.c`) documents that the GICv3 carrier's
 * registered SPI range is `[32, 1024)`, and the GICv3 architectural SPI
 * space itself caps at 1019 -- 1198 is outside both. The one place in this
 * repository that had the identical problem (xHCI, physical AIC lines
 * 1274/1292) was fixed by publishing LOW GSIV aliases in the DSDT (37, 39)
 * translated to the real physical line by a CSRT ALI2 table, plus
 * re-applying the native AIC mask after the AIC2/AIC3 handoff -- not by
 * using the raw high line number. Mu's own `DISP.asl` reached the same
 * conclusion independently for the display driver: "physical AIC lines
 * 932-935/911 have not yet been proven as usable Windows GSIVs. The driver
 * therefore selects bounded polling." COM0's DSDT does neither of those
 * two proven mitigations -- it publishes the raw physical line 1198
 * directly, unaliased. This driver therefore treats RX interrupts as
 * unproven and always also polls (see apple_serial_build_ucon and
 * AppleSerial.c's poll-timer fallback) rather than depending on GSIV 1198
 * ever firing.
 *
 * This module is pure register-offset/bit-layout arithmetic: no MMIO,
 * ACPI, or WDK dependency, so it host-tests identically to how it runs in
 * the kernel driver. No literal MMIO base address lives here -- ACPI _CRS
 * supplies it to the caller at runtime.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Register offsets (m1n1 src/uart_regs.h, byte-for-byte) ---- */
enum {
    APPLE_SERIAL_REG_ULCON    = 0x000, /* UNVERIFIED BY THIS DRIVER: see note below. */
    APPLE_SERIAL_REG_UCON     = 0x004,
    APPLE_SERIAL_REG_UFCON    = 0x008, /* UNVERIFIED BY THIS DRIVER: see note below. */
    APPLE_SERIAL_REG_UTRSTAT  = 0x010,
    APPLE_SERIAL_REG_UERSTAT  = 0x014, /* settled: see UERSTAT section below. */
    APPLE_SERIAL_REG_UFSTAT   = 0x018,
    APPLE_SERIAL_REG_UTXH     = 0x020,
    APPLE_SERIAL_REG_URXH     = 0x024,
    APPLE_SERIAL_REG_UBRDIV   = 0x028,
    APPLE_SERIAL_REG_UFRACVAL = 0x02c, /* UNVERIFIED BY THIS DRIVER: see note below. */
};

/*
 * ULCON/UFCON status, corrected: Asahi Linux's `s3c24xx_serial_set_
 * termios()` DOES program ULCON (word length/parity/stop bits, standard
 * S3C2410 LCON encoding) and UFCON (FIFO reset/trigger bits) for the Apple
 * S5L UART, unconditionally, with no TYPE_APPLE_S5L skip -- so these
 * registers are real and working on this silicon; Mu's UEFI comment ("it
 * seems like LCON and FCON are not used on Apple platforms?") reflects only
 * that UEFI's console never needs anything but 8-N-1, not that the
 * hardware ignores the registers. This driver still deliberately does NOT
 * program ULCON/UFCON and still fails closed on any non-8-N-1 request (see
 * apple_serial_line_control_supported) -- not because the registers are
 * unverified, but because implementing full line-control programming is
 * out of scope for this pass; every observed implementation (m1n1, UEFI,
 * and this driver) runs 8-N-1, which is exactly what a fixed divider-only
 * UBRDIV program already produces without touching ULCON at all. UFRACVAL
 * remains genuinely unused by every implementation, Linux included.
 */

#define APPLE_SERIAL_MMIO_LENGTH 0x1000u /* DSDT COM0 _CRS RangeLength. */

/*
 * UTRSTAT bits. RXD/TXBE/TXE offsets confirmed by m1n1's own
 * uart_putbyte()/uart_getbyte() polling loop. RXTO_LEGACY/RXTHRESH/
 * TXTHRESH/RXTO and the full ALL_FLAGS clear mask below are corrected
 * against Asahi Linux's `include/linux/serial_s3c.h`
 * (APPLE_S5L_UTRSTAT_RXTO_LEGACY/RXTHRESH/TXTHRESH/RXTO/ALL_FLAGS) and
 * `apple_serial_handle_irq()` in samsung_tty.c -- the m1n1-only version of
 * this header was missing RXTO_LEGACY entirely (see the UCON note below
 * for why that mattered).
 */
#define APPLE_SERIAL_UTRSTAT_RXD          (1u << 0) /* receive data ready */
#define APPLE_SERIAL_UTRSTAT_TXBE         (1u << 1) /* transmit buffer empty */
#define APPLE_SERIAL_UTRSTAT_TXE          (1u << 2) /* transmitter fully drained */
#define APPLE_SERIAL_UTRSTAT_RXTO_LEGACY  (1u << 3)
#define APPLE_SERIAL_UTRSTAT_RXTHRESH     (1u << 4)
#define APPLE_SERIAL_UTRSTAT_TXTHRESH     (1u << 5)
#define APPLE_SERIAL_UTRSTAT_RXTO         (1u << 9)

/*
 * Linux's apple_serial_handle_irq() acknowledges the whole RX group
 * (RXTHRESH|RXTO|RXTO_LEGACY) together whenever any one of them is
 * pending, and TXTHRESH separately -- not "echo back only the bits
 * observed set". apple_serial_irq_clear_value() below reproduces that
 * exact grouping rather than a generic passthrough.
 */
#define APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK \
    (APPLE_SERIAL_UTRSTAT_RXTHRESH | APPLE_SERIAL_UTRSTAT_RXTO | \
     APPLE_SERIAL_UTRSTAT_RXTO_LEGACY)
#define APPLE_SERIAL_UTRSTAT_TX_GROUP_MASK APPLE_SERIAL_UTRSTAT_TXTHRESH
#define APPLE_SERIAL_UTRSTAT_IRQ_CLEAR_MASK \
    (APPLE_SERIAL_UTRSTAT_RX_GROUP_MASK | APPLE_SERIAL_UTRSTAT_TX_GROUP_MASK)

/* Linux `APPLE_S5L_UTRSTAT_ALL_FLAGS = GENMASK(9, 3)`: the full sticky-flag
 * clear written once at startup/shutdown (covers bits 3-9 inclusive,
 * i.e. every named flag above plus reserved bits 6-8, which are harmless
 * no-ops to clear). Distinct from the per-interrupt IRQ_CLEAR_MASK, which
 * only ever fires as the two named groups. */
#define APPLE_SERIAL_UTRSTAT_ALL_FLAGS 0x3f8u

/* UFSTAT fields (m1n1 uart_regs.h), raw-8900 reading -- see the SAM5250
 * note at the top of this file. */
#define APPLE_SERIAL_UFSTAT_RXCNT_SHIFT 0u
#define APPLE_SERIAL_UFSTAT_RXCNT_MASK  0xfu
#define APPLE_SERIAL_UFSTAT_TXCNT_SHIFT 4u
#define APPLE_SERIAL_UFSTAT_TXCNT_MASK  0xfu
#define APPLE_SERIAL_UFSTAT_RXFULL      (1u << 8)
#define APPLE_SERIAL_UFSTAT_TXFULL      (1u << 9)

/*
 * UCON bits -- SETTLED against Asahi Linux's `apple_s5l_serial_startup()`
 * and `include/linux/serial_s3c.h`, which is a real, hardware-validated
 * bring-up sequence (m1n1's own console never writes UCON at all, so the
 * m1n1-only version of this header was corroborated only by the
 * hypervisor's guest model). Two corrections from that m1n1-only version:
 *
 *   1. RXMODE/TXMODE field values match: `S3C64XX_UCON_RXMODE_CPU`/
 *      `_TXMODE_CPU` are both `(1 << shift)`, i.e. UCON_MODE_IRQ = 1 was
 *      already right.
 *   2. RXTO_LEGACY_ENA (bit 11) was MISSING. Linux's real startup sequence
 *      sets THREE RX bits together -- RXTHRESH_ENA, RXTO_ENA, AND
 *      RXTO_LEGACY_ENA -- not two. Whichever timeout mechanism a given
 *      chip revision actually implements, Linux enables both defensively;
 *      this driver now does the same (see apple_serial_build_ucon).
 *
 * Linux also demonstrates that TX-interrupt mode (TXMODE=CPU +
 * TXTHRESH_ENA) works on real hardware -- Apple's TX IRQ is edge
 * triggered, so Linux "kicks" it by writing the first bytes directly, then
 * lets TXTHRESH interrupts drive the rest. This driver deliberately keeps
 * TX synchronous/polled anyway (see AppleSerial.c): UTRSTAT.TXBE is a
 * real, correctly-used status bit in all four implementations (m1n1,
 * AppleUartSerialPortLib, Linux, and this driver), so polling it remains
 * correct -- just less efficient under sustained heavy write load than
 * Linux's interrupt-driven TX. That is a deliberate simplicity tradeoff,
 * not an unverified hardware assumption.
 */
#define APPLE_SERIAL_UCON_RXMODE_SHIFT      0u
#define APPLE_SERIAL_UCON_RXMODE_MASK       0x3u
#define APPLE_SERIAL_UCON_TXMODE_SHIFT      2u
#define APPLE_SERIAL_UCON_TXMODE_MASK       0x3u
#define APPLE_SERIAL_UCON_MODE_OFF          0u
#define APPLE_SERIAL_UCON_MODE_IRQ          1u
#define APPLE_SERIAL_UCON_RXTO_ENA          (1u << 9)
#define APPLE_SERIAL_UCON_RXTO_LEGACY_ENA   (1u << 11)
#define APPLE_SERIAL_UCON_RXTHRESH_ENA      (1u << 12)
#define APPLE_SERIAL_UCON_TXTHRESH_ENA      (1u << 13)

/* m1n1 `src/uart.c`: `#define UART_CLOCK 24000000`. */
#define APPLE_SERIAL_CLOCK_HZ 24000000u

/*
 * Baud divider, mirroring m1n1 uart_setbaud() exactly:
 *   UBRDIV = ((UART_CLOCK / baud + 7) / 16) - 1
 * Realized baud is UART_CLOCK / (16 * (UBRDIV + 1)). Returns UINT32_MAX on
 * an invalid (zero) baud so callers fail closed instead of dividing by
 * zero; clamps to 0 (the fastest divider the register can express) instead
 * of underflowing past zero for a baud faster than clock/16.
 */
uint32_t apple_serial_ubrdiv(uint32_t clock_hz, uint32_t baud);
uint32_t apple_serial_realized_baud(uint32_t clock_hz, uint32_t ubrdiv);

/* Status decoders (take a UTRSTAT/UFSTAT snapshot value). */
bool     apple_serial_tx_ready(uint32_t utrstat);   /* room to write a byte */
bool     apple_serial_tx_idle(uint32_t utrstat);    /* fully drained */
bool     apple_serial_rx_ready(uint32_t utrstat);   /* a byte is available */
uint32_t apple_serial_tx_fifo_count(uint32_t ufstat);
uint32_t apple_serial_rx_fifo_count(uint32_t ufstat);

/* Builds the UCON value for RX-interrupt-mode enable/disable, matching
 * Asahi Linux's apple_s5l_serial_startup()/stop_rx(): when enabled, sets
 * RXMODE=IRQ plus all three RX status-generating bits (RXTHRESH_ENA,
 * RXTO_ENA, RXTO_LEGACY_ENA); when disabled, clears RXMODE back to OFF and
 * clears all three. TX always stays in poll mode
 * (APPLE_SERIAL_UCON_MODE_OFF) -- see the UCON provenance note above for
 * why that is a deliberate simplicity choice, not an unverified one. */
uint32_t apple_serial_build_ucon(bool rx_interrupt_enable);

/* Masks a raw UTRSTAT snapshot down to the write-1-to-clear interrupt
 * group bits (RX_GROUP_MASK | TX_GROUP_MASK; 0 if none are pending -- e.g.
 * a spurious/shared line interrupt). */
uint32_t apple_serial_irq_status(uint32_t utrstat);

/* Builds the value to write back to UTRSTAT to acknowledge `pending`,
 * matching Linux's apple_serial_handle_irq() grouping exactly: if any RX
 * group bit is pending, the whole RX_GROUP_MASK is cleared together (not
 * just the individual bit(s) observed set); TX_GROUP_MASK is cleared
 * independently if TXTHRESH is pending. Ignores any bit outside
 * APPLE_SERIAL_UTRSTAT_IRQ_CLEAR_MASK, so a caller can pass a raw pending
 * value safely. */
uint32_t apple_serial_irq_clear_value(uint32_t pending);

/*
 * Line-control legality. Fail closed: this UART has never been shown (by
 * m1n1 or AppleUartSerialPortLib) to honor a word-length/parity/stop-bit
 * register write -- ULCON/UFCON are present at their documented offsets
 * but neither known-good implementation ever programs them. The only
 * configuration this driver claims to support is what every observed
 * implementation actually runs the hardware at: 8 data bits, no parity,
 * one stop bit. WordLength/Parity/StopBits use the exact numeric encoding
 * of NT's SERIAL_LINE_CONTROL (WordLength as a raw bit count; Parity 0 ==
 * NO_PARITY; StopBits 0 == STOP_BIT_1), so this function can be called
 * directly with values pulled from that structure.
 */
bool apple_serial_line_control_supported(
    uint8_t word_length,
    uint8_t parity,
    uint8_t stop_bits
    );

/*
 * Handshake/flow-control legality. This UART has no modem control lines
 * (no CTS/DSR/DCD/RI, no RTS) -- neither m1n1 nor AppleUartSerialPortLib
 * models or reads any such pin for this device, and the DSDT _CRS for
 * \_SB.COM0 publishes only one MMIO window and one interrupt, no GPIO
 * modem lines. Reject any request for hardware handshaking on those
 * signals; accept everything else (including XON/XOFF software flow
 * control, which needs no modem line). `control_handshake` and
 * `flow_replace` use the exact bit values of NT's SERIAL_HANDFLOW
 * ControlHandShake/FlowReplace fields (SERIAL_DTR_HANDSHAKE 0x02,
 * SERIAL_CTS_HANDSHAKE 0x08, SERIAL_DSR_HANDSHAKE 0x10,
 * SERIAL_DCD_HANDSHAKE 0x20, SERIAL_RTS_HANDSHAKE 0x80).
 */
bool apple_serial_handshake_supported(
    uint32_t control_handshake,
    uint32_t flow_replace
    );

/* ---- Generic byte ring buffer: the software TX/RX queues. Caller owns
 * the backing storage (no allocation here), so the same code host-tests
 * with a malloc'd buffer and runs in the kernel with a fixed-size array
 * embedded in the device context. ---- */
typedef struct apple_serial_ring {
    uint8_t *storage;
    size_t capacity;
    size_t head;  /* index of the next byte to pop */
    size_t count; /* number of valid bytes currently queued */
} apple_serial_ring_t;

void   apple_serial_ring_init(apple_serial_ring_t *ring, uint8_t *storage, size_t capacity);
void   apple_serial_ring_reset(apple_serial_ring_t *ring);
size_t apple_serial_ring_count(const apple_serial_ring_t *ring);
size_t apple_serial_ring_free(const apple_serial_ring_t *ring);
bool   apple_serial_ring_push(apple_serial_ring_t *ring, uint8_t byte);
bool   apple_serial_ring_pop(apple_serial_ring_t *ring, uint8_t *out_byte);
/* Pops up to `length` bytes into `out`, returns the number actually popped. */
size_t apple_serial_ring_pop_many(apple_serial_ring_t *ring, uint8_t *out, size_t length);

/*
 * UERSTAT (line-status error register) -- SETTLED. Present at 0x014 in
 * every register map this project has seen but never read by any prior
 * implementation here (m1n1, AppleUartSerialPortLib). Asahi Linux's
 * `s3c24xx_serial_rx_drain_fifo()` reads it once per received byte,
 * unconditionally, for the Apple S5L variant, using the plain
 * S3C2410_UERSTAT_* bit layout with no Apple-specific override:
 * OVERRUN=bit0, FRAME=bit2, BREAK=bit3. (There are two conflicting
 * candidate PARITY bit positions inside samsung_tty.c itself -- a local
 * `#define S3C2410_UERSTAT_PARITY (0x1000)` shadows the generic
 * `S3C2443_UERSTAT_PARITY (1<<1)` right above the very function that uses
 * it, and the drain loop takes the shadowed 0x1000 one. Since this driver
 * never enables parity (apple_serial_line_control_supported fails closed
 * to NO_PARITY), which bit position is authoritative is moot in practice;
 * parity detection is deliberately not modeled here for that reason, and
 * only OVERRUN/FRAME/BREAK are decoded.)
 */
#define APPLE_SERIAL_UERSTAT_OVERRUN (1u << 0)
#define APPLE_SERIAL_UERSTAT_FRAME   (1u << 2)
#define APPLE_SERIAL_UERSTAT_BREAK   (1u << 3)

bool apple_serial_uerstat_overrun(uint32_t uerstat);
bool apple_serial_uerstat_frame(uint32_t uerstat);
bool apple_serial_uerstat_break(uint32_t uerstat);

/*
 * Pending-blocking-read ownership arbiter: the pure "who gets to complete
 * this request" logic behind AppleSerial.c's cancel-safe pended read.
 * Exactly one of {data arrival (ISR/DPC/poll timer), total-timeout, an
 * explicit cancel, or a D0-exit power-down} may "win" the race to complete
 * a single outstanding blocking read; every other contender must become a
 * no-op. This struct and its two functions model only that ownership
 * race -- not the WDFREQUEST/WDFTIMER mechanics themselves, which cannot
 * be host-tested on macOS (no WDF runtime) -- so the actual contested
 * decision AppleSerial.c's D0Exit/DPC/timer/cancel paths all rely on is
 * covered by tests/run-host-tests.sh even though the driver as a whole is
 * not.
 */
typedef struct apple_serial_pending_read {
    bool armed;
} apple_serial_pending_read_t;

void apple_serial_pending_read_init(apple_serial_pending_read_t *pending);
/* Called when a read has no data and must block. Returns true (armed) if
 * no read was already pending; false if one was already in flight (the
 * caller must reject the new request, e.g. STATUS_DEVICE_BUSY). */
bool apple_serial_pending_read_arm(apple_serial_pending_read_t *pending);
/* Called by whichever of {data, timeout, cancel, power-down} gets there
 * first. Returns true (and disarms) exactly once per arm(); every
 * subsequent caller in the same race sees false and must not touch the
 * request again -- it has already been completed by the winner. */
bool apple_serial_pending_read_take(apple_serial_pending_read_t *pending);

#endif /* NTASI_APPLE_SERIAL_CORE_H */
