/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_GPIO_CORE_H
#define NTASI_APPLE_GPIO_CORE_H

/*
 * Apple SoC GPIO / pin-controller per-pin register model, host-testable seam.
 *
 * CLEAN-ROOM REIMPLEMENTATION: this file models documented Apple Silicon
 * GPIO/pinctrl register behavior. It was written from scratch after reading
 * the GPL-2.0-only Asahi Linux driver
 * `drivers/pinctrl/pinctrl-apple-gpio.c` *only* to understand what the
 * hardware does; no source text, identifiers, comments, or file structure
 * from that driver were copied. Register bit positions are a property of
 * the physical chip, not of the GPL driver's expression of them, and are
 * re-derived independently below in original code and original prose.
 *
 * A second, independent confirmation of the field layout: this repo's own
 * (GPL-2.0-only, being retired -- see README.md) `AppleSpiHid/AppleGpio.c`
 * used the same DATA/MODE/PERIPH/INPUT_ENABLE/GROUP field positions to
 * drive real j316s hardware in `AppleSpi3Diag` (pin 194 output-enable, nub
 * pin 6 level-low interrupt) -- see
 * `drivers/AppleSpi3Diag/README.md` "Provenance and license" and the
 * hardware-acceptance notes in `drivers/AppleSpi3Diag/README.md` versions
 * 0.15+. That is behavioral corroboration on real silicon, not a source
 * copy: this file's field masks/shifts, enum names, function names, and
 * comments are all original.
 *
 * No MIT m1n1 source models this register: `repos/m1n1/src` has no general
 * GPIO/pinctrl driver (checked 2026-07-24; the only GPIO-adjacent code is
 * `dcp.c`'s narrow SMC-GPIO power-enable helper, which does not touch this
 * register at all -- it calls through SMC, a different mechanism).
 *
 * ---- Register layout ----
 *
 * Each pin `n` (0-based; the pin count is instance-specific platform data,
 * never a hardware constant -- different Apple GPIO block instances, e.g.
 * the AP pinctrl block vs. a small nub/PMU GPIO block, have very different
 * pin counts) owns one 32-bit register at byte offset `4*n` from the
 * block's MMIO base. It is a single combined configuration+status
 * register -- there is no separate direction, data, or pull register --
 * so every field change must be a read-modify-write that preserves the
 * other fields.
 *
 *   Field      Bits     Meaning
 *   ---------  -------  ------------------------------------------------
 *   DATA       [0]      Output drive level when MODE==Output; live input
 *                        sample when MODE is one of the input variants.
 *   MODE       [3:1]    Pin function mode. 1=output driver; 2..6=input
 *                        with an interrupt trigger sensitivity armed
 *                        (level-high, level-low, edge-rising, edge-
 *                        falling, edge-either); 7=input, interrupt
 *                        generation off. 0 is not a mode this reference
 *                        exercises; treated as reserved/unknown and never
 *                        emitted by this code.
 *   PERIPH     [6:5]    Alternate (non-GPIO) peripheral function select;
 *                        0 selects plain GPIO.
 *   PULL       [8:7]    Pull resistor: off / pull-down / strong pull-up /
 *                        pull-up. Field position only -- see note below.
 *   INPUT_EN   [9]      Input buffer enable. Must be set for the pad's
 *                        live level to be sampled (all input/interrupt
 *                        modes); also forced on when selecting a
 *                        peripheral function.
 *   DRIVE_LO   [11:10]  Output drive strength, low 2 bits of a 4-bit
 *                        value split across two sub-fields (paired with
 *                        DRIVE_HI below).
 *   SCHMITT    [15]     Schmitt-trigger input hysteresis enable.
 *   GROUP      [18:16]  Interrupt-group routing selector: which of the
 *                        block's aggregated parent interrupt lines an
 *                        armed pin's event is reported on. 3 bits wide,
 *                        so 0..7 is everything the field can represent;
 *                        how many of those groups are actually wired to
 *                        an interrupt controller on a given SoC/ACPI
 *                        companion is platform data, out of scope here.
 *   LOCK       [21]     Pin configuration lock. Observed as a read-only
 *                        status bit; this code never sets it.
 *   DRIVE_HI   [23:22]  Output drive strength, high 2 bits (see
 *                        DRIVE_LO).
 *
 * Field-position note: DATA, MODE, PERIPH, INPUT_EN, and GROUP are fields
 * a real driver actively reads and read-modify-writes (mode switches,
 * value get/set, peripheral mux, interrupt group/trigger/ack) -- that is
 * behavior corroborated by this repo's own hardware-accepted bring-up
 * cited above. PULL, DRIVE_LO/HI, SCHMITT, and LOCK are modeled here at
 * the field-position level only (so callers can decode and, for PULL,
 * build them): the reference material gives no evidence any software
 * ever *writes* those bits -- on real hardware they appear to be left at
 * whatever firmware/bootloader programmed. Treat `apple_gpio_build_set_pull`
 * as "correct field placement, unverified effective behavior," not a
 * confirmed hardware operation.
 *
 * ---- Interrupt pending/ack status registers ----
 *
 * A second region of the same MMIO block holds one 32-bit pending/ack
 * status word per 32 pins per interrupt group, with groups spaced 0x40
 * bytes apart starting at byte offset 0x800:
 *
 *   status_word_offset(pin, group) = 0x800 + 0x40*group + 4*(pin/32)
 *   bit_within_word(pin)           = pin % 32
 *
 * A pin's pending bit reads 1 on an armed event and is cleared by
 * writing a 1 back to that same bit (write-1-to-clear) in the status
 * word addressed by the pin's *current* GROUP field -- so acknowledging
 * an interrupt requires reading the pin register first to learn which
 * group's status word to touch.
 *
 * Pure C, no MMIO/WDK dependencies: everything here is a value-in/
 * value-out transform over a 32-bit register snapshot, so it can be
 * exhaustively unit tested without mocking any hardware.
 */

#include <stdbool.h>
#include <stdint.h>

/* ---- Per-pin GPIOx register field layout ---- */

#define APPLE_GPIO_REG_STRIDE 4u /* byte stride between pin registers */

#define APPLE_GPIO_DATA_MASK 0x00000001u

#define APPLE_GPIO_MODE_SHIFT 1u
#define APPLE_GPIO_MODE_MASK 0x0000000Eu

#define APPLE_GPIO_PERIPH_SHIFT 5u
#define APPLE_GPIO_PERIPH_MASK 0x00000060u

#define APPLE_GPIO_PULL_SHIFT 7u
#define APPLE_GPIO_PULL_MASK 0x00000180u

#define APPLE_GPIO_INPUT_EN_MASK 0x00000200u

#define APPLE_GPIO_DRIVE_LO_SHIFT 10u
#define APPLE_GPIO_DRIVE_LO_MASK 0x00000C00u

#define APPLE_GPIO_SCHMITT_MASK 0x00008000u

#define APPLE_GPIO_GROUP_SHIFT 16u
#define APPLE_GPIO_GROUP_MASK 0x00070000u

#define APPLE_GPIO_LOCK_MASK 0x00200000u

#define APPLE_GPIO_DRIVE_HI_SHIFT 22u
#define APPLE_GPIO_DRIVE_HI_MASK 0x00C00000u

/* Largest value each field can hold, from its bit width (not a guessed
 * platform limit). */
#define APPLE_GPIO_MAX_GROUP 7u    /* 3-bit field */
#define APPLE_GPIO_MAX_PERIPH 3u   /* 2-bit field */
#define APPLE_GPIO_MAX_PULL 3u     /* 2-bit field */
#define APPLE_GPIO_MAX_DRIVE 15u   /* 4-bit combined DRIVE_LO|DRIVE_HI value */

/* ---- Interrupt pending/ack status region ---- */

#define APPLE_GPIO_IRQ_STATUS_BASE 0x800u
#define APPLE_GPIO_IRQ_GROUP_STRIDE 0x40u
#define APPLE_GPIO_PINS_PER_STATUS_WORD 32u

/* MODE field encodings (bits [3:1]). */
enum apple_gpio_mode {
    APPLE_GPIO_MODE_RESERVED_0 = 0,
    APPLE_GPIO_MODE_OUTPUT = 1,
    APPLE_GPIO_MODE_INPUT_IRQ_HIGH = 2,
    APPLE_GPIO_MODE_INPUT_IRQ_LOW = 3,
    APPLE_GPIO_MODE_INPUT_IRQ_RISING = 4,
    APPLE_GPIO_MODE_INPUT_IRQ_FALLING = 5,
    APPLE_GPIO_MODE_INPUT_IRQ_EDGE_ANY = 6,
    APPLE_GPIO_MODE_INPUT_IRQ_OFF = 7
};

/* PULL field encodings (bits [8:7]). */
enum apple_gpio_pull {
    APPLE_GPIO_PULL_OFF = 0,
    APPLE_GPIO_PULL_DOWN = 1,
    APPLE_GPIO_PULL_UP_STRONG = 2,
    APPLE_GPIO_PULL_UP = 3
};

/*
 * Interrupt trigger sensitivity, exposed to callers configuring an
 * interrupt-capable pin. Values are chosen to equal the corresponding
 * MODE encoding directly (APPLE_GPIO_TRIGGER_NONE doubles as "interrupt
 * generation off", matching APPLE_GPIO_MODE_INPUT_IRQ_OFF).
 */
enum apple_gpio_trigger {
    APPLE_GPIO_TRIGGER_NONE = APPLE_GPIO_MODE_INPUT_IRQ_OFF,
    APPLE_GPIO_TRIGGER_LEVEL_HIGH = APPLE_GPIO_MODE_INPUT_IRQ_HIGH,
    APPLE_GPIO_TRIGGER_LEVEL_LOW = APPLE_GPIO_MODE_INPUT_IRQ_LOW,
    APPLE_GPIO_TRIGGER_EDGE_RISING = APPLE_GPIO_MODE_INPUT_IRQ_RISING,
    APPLE_GPIO_TRIGGER_EDGE_FALLING = APPLE_GPIO_MODE_INPUT_IRQ_FALLING,
    APPLE_GPIO_TRIGGER_EDGE_ANY = APPLE_GPIO_MODE_INPUT_IRQ_EDGE_ANY
};

struct apple_gpio_pin_state {
    uint32_t raw;
    uint32_t data;
    enum apple_gpio_mode mode;
    uint32_t peripheral;
    enum apple_gpio_pull pull;
    bool input_enabled;
    uint32_t drive_strength;
    bool schmitt_enabled;
    uint32_t group;
    bool locked;
};

/* Byte offset of pin `pin`'s register from the block's MMIO base. */
uint32_t apple_gpio_pin_offset(uint32_t pin);

/* Decode a raw GPIOx register snapshot into its fields. `out` must not be
 * NULL. */
void apple_gpio_decode(uint32_t raw, struct apple_gpio_pin_state *out);

/*
 * Build the new raw register value for each read-modify-write pin
 * operation, given the pin's *current* raw register value. The intended
 * wiring (see AppleGpio.c) is: read the pin register, pass the value to
 * one of these, write the result back. Each function touches only the
 * field(s) the corresponding operation is documented to affect above and
 * leaves every other bit untouched. Out-of-range inputs (e.g. a 3-bit
 * group value greater than 7) are masked down to the field width rather
 * than corrupting adjacent bits.
 */
uint32_t apple_gpio_build_configure_output(uint32_t raw, int value);
uint32_t apple_gpio_build_configure_input(uint32_t raw);
uint32_t apple_gpio_build_set_value(uint32_t raw, int value);
uint32_t apple_gpio_build_set_peripheral(uint32_t raw, uint32_t function);
uint32_t apple_gpio_build_set_pull(uint32_t raw, enum apple_gpio_pull pull);
uint32_t apple_gpio_build_configure_interrupt(uint32_t raw,
                                               enum apple_gpio_trigger trigger,
                                               uint32_t group);
uint32_t apple_gpio_build_set_trigger(uint32_t raw,
                                       enum apple_gpio_trigger trigger);
uint32_t apple_gpio_build_mask_interrupt(uint32_t raw);

/* Interrupt pending/ack status-word addressing (second MMIO region). */
uint32_t apple_gpio_interrupt_status_offset(uint32_t pin, uint32_t group);
uint32_t apple_gpio_interrupt_mask(uint32_t pin);
bool apple_gpio_interrupt_is_pending(uint32_t status_word, uint32_t pin);
uint32_t apple_gpio_interrupt_ack_value(uint32_t pin);

/*
 * Fail-closed bounds checks derived purely from field widths and
 * caller-supplied instance data -- never a guessed platform pin count.
 * `pin_count` of 0 means "unknown/unconfigured" and every pin is
 * reported invalid.
 */
bool apple_gpio_pin_is_valid(uint32_t pin, uint32_t pin_count);
bool apple_gpio_group_is_valid(uint32_t group);
bool apple_gpio_peripheral_is_valid(uint32_t function);
bool apple_gpio_pull_is_valid(uint32_t pull);

#endif
