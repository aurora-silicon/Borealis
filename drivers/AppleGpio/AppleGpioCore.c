/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleGpioCore.h"

#include <stddef.h>

/*
 * Compile-time field-position asserts. These pin the register layout
 * documented in AppleGpioCore.h against the actual mask/shift constants,
 * and prove the fields do not overlap within the 32-bit register.
 */
_Static_assert(APPLE_GPIO_REG_STRIDE == 4u,
               "pin registers are 4 bytes (32 bits) apart");

_Static_assert(APPLE_GPIO_DATA_MASK == 0x00000001u, "DATA is bit 0");
_Static_assert(APPLE_GPIO_MODE_MASK == (0x7u << APPLE_GPIO_MODE_SHIFT),
               "MODE is a 3-bit field starting at bit 1");
_Static_assert(APPLE_GPIO_MODE_SHIFT == 1u, "MODE starts at bit 1");
_Static_assert(APPLE_GPIO_PERIPH_MASK == (0x3u << APPLE_GPIO_PERIPH_SHIFT),
               "PERIPH is a 2-bit field starting at bit 5");
_Static_assert(APPLE_GPIO_PERIPH_SHIFT == 5u, "PERIPH starts at bit 5");
_Static_assert(APPLE_GPIO_PULL_MASK == (0x3u << APPLE_GPIO_PULL_SHIFT),
               "PULL is a 2-bit field starting at bit 7");
_Static_assert(APPLE_GPIO_PULL_SHIFT == 7u, "PULL starts at bit 7");
_Static_assert(APPLE_GPIO_INPUT_EN_MASK == (1u << 9), "INPUT_EN is bit 9");
_Static_assert(APPLE_GPIO_DRIVE_LO_MASK ==
                   (0x3u << APPLE_GPIO_DRIVE_LO_SHIFT),
               "DRIVE_LO is a 2-bit field starting at bit 10");
_Static_assert(APPLE_GPIO_DRIVE_LO_SHIFT == 10u, "DRIVE_LO starts at bit 10");
_Static_assert(APPLE_GPIO_SCHMITT_MASK == (1u << 15), "SCHMITT is bit 15");
_Static_assert(APPLE_GPIO_GROUP_MASK == (0x7u << APPLE_GPIO_GROUP_SHIFT),
               "GROUP is a 3-bit field starting at bit 16");
_Static_assert(APPLE_GPIO_GROUP_SHIFT == 16u, "GROUP starts at bit 16");
_Static_assert(APPLE_GPIO_LOCK_MASK == (1u << 21), "LOCK is bit 21");
_Static_assert(APPLE_GPIO_DRIVE_HI_MASK ==
                   (0x3u << APPLE_GPIO_DRIVE_HI_SHIFT),
               "DRIVE_HI is a 2-bit field starting at bit 22");
_Static_assert(APPLE_GPIO_DRIVE_HI_SHIFT == 22u, "DRIVE_HI starts at bit 22");

/*
 * No two fields may share a bit. If every mask below is pairwise disjoint,
 * their arithmetic sum equals their bitwise OR; if any pair shared a bit,
 * the sum would differ from the OR (the shared bit would be counted twice
 * in the sum but only once in the OR). This is a single compile-time proof
 * of disjointness across all ten fields at once.
 */
_Static_assert((APPLE_GPIO_DATA_MASK + APPLE_GPIO_MODE_MASK +
                APPLE_GPIO_PERIPH_MASK + APPLE_GPIO_PULL_MASK +
                APPLE_GPIO_INPUT_EN_MASK + APPLE_GPIO_DRIVE_LO_MASK +
                APPLE_GPIO_SCHMITT_MASK + APPLE_GPIO_GROUP_MASK +
                APPLE_GPIO_LOCK_MASK + APPLE_GPIO_DRIVE_HI_MASK) ==
                   (APPLE_GPIO_DATA_MASK | APPLE_GPIO_MODE_MASK |
                    APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_PULL_MASK |
                    APPLE_GPIO_INPUT_EN_MASK | APPLE_GPIO_DRIVE_LO_MASK |
                    APPLE_GPIO_SCHMITT_MASK | APPLE_GPIO_GROUP_MASK |
                    APPLE_GPIO_LOCK_MASK | APPLE_GPIO_DRIVE_HI_MASK),
               "GPIOx register fields must not overlap");

_Static_assert(APPLE_GPIO_MAX_GROUP == (APPLE_GPIO_GROUP_MASK >>
                                         APPLE_GPIO_GROUP_SHIFT),
               "MAX_GROUP matches the 3-bit GROUP field width");
_Static_assert(APPLE_GPIO_MAX_PERIPH == (APPLE_GPIO_PERIPH_MASK >>
                                          APPLE_GPIO_PERIPH_SHIFT),
               "MAX_PERIPH matches the 2-bit PERIPH field width");
_Static_assert(APPLE_GPIO_MAX_PULL == (APPLE_GPIO_PULL_MASK >>
                                        APPLE_GPIO_PULL_SHIFT),
               "MAX_PULL matches the 2-bit PULL field width");
_Static_assert(APPLE_GPIO_MAX_DRIVE ==
                   ((APPLE_GPIO_DRIVE_LO_MASK >> APPLE_GPIO_DRIVE_LO_SHIFT) |
                    ((APPLE_GPIO_DRIVE_HI_MASK >> APPLE_GPIO_DRIVE_HI_SHIFT)
                     << 2)),
               "MAX_DRIVE matches the combined 4-bit DRIVE_LO|DRIVE_HI width");

_Static_assert(APPLE_GPIO_IRQ_STATUS_BASE == 0x800u,
               "interrupt status region starts at byte offset 0x800");
_Static_assert(APPLE_GPIO_IRQ_GROUP_STRIDE == 0x40u,
               "each interrupt group's status words span 0x40 bytes");
_Static_assert(APPLE_GPIO_PINS_PER_STATUS_WORD == 32u,
               "one status word covers 32 pins");

uint32_t apple_gpio_pin_offset(uint32_t pin)
{
    return pin * APPLE_GPIO_REG_STRIDE;
}

void apple_gpio_decode(uint32_t raw, struct apple_gpio_pin_state *out)
{
    if (out == NULL)
        return;

    out->raw = raw;
    out->data = raw & APPLE_GPIO_DATA_MASK;
    out->mode = (enum apple_gpio_mode)((raw & APPLE_GPIO_MODE_MASK) >>
                                        APPLE_GPIO_MODE_SHIFT);
    out->peripheral = (raw & APPLE_GPIO_PERIPH_MASK) >>
        APPLE_GPIO_PERIPH_SHIFT;
    out->pull = (enum apple_gpio_pull)((raw & APPLE_GPIO_PULL_MASK) >>
                                        APPLE_GPIO_PULL_SHIFT);
    out->input_enabled = (raw & APPLE_GPIO_INPUT_EN_MASK) != 0u;
    out->drive_strength =
        ((raw & APPLE_GPIO_DRIVE_LO_MASK) >> APPLE_GPIO_DRIVE_LO_SHIFT) |
        (((raw & APPLE_GPIO_DRIVE_HI_MASK) >> APPLE_GPIO_DRIVE_HI_SHIFT)
         << 2);
    out->schmitt_enabled = (raw & APPLE_GPIO_SCHMITT_MASK) != 0u;
    out->group = (raw & APPLE_GPIO_GROUP_MASK) >> APPLE_GPIO_GROUP_SHIFT;
    out->locked = (raw & APPLE_GPIO_LOCK_MASK) != 0u;
}

uint32_t apple_gpio_build_configure_output(uint32_t raw, int value)
{
    /*
     * Selecting plain-GPIO output implicitly leaves the peripheral-function
     * select at GPIO (0): a pin cannot simultaneously drive as GPIO output
     * and route to an alternate peripheral function, so switching to
     * output clears PERIPH along with setting MODE and DATA.
     */
    uint32_t mask = APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK |
        APPLE_GPIO_DATA_MASK;
    uint32_t set = (uint32_t)APPLE_GPIO_MODE_OUTPUT << APPLE_GPIO_MODE_SHIFT;

    if (value)
        set |= APPLE_GPIO_DATA_MASK;
    return (raw & ~mask) | set;
}

uint32_t apple_gpio_build_configure_input(uint32_t raw)
{
    /* Plain input, interrupt generation off; also clears PERIPH/DATA for
     * the same reason as configure_output. */
    uint32_t mask = APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK |
        APPLE_GPIO_DATA_MASK | APPLE_GPIO_INPUT_EN_MASK;
    uint32_t set = ((uint32_t)APPLE_GPIO_MODE_INPUT_IRQ_OFF <<
                     APPLE_GPIO_MODE_SHIFT) | APPLE_GPIO_INPUT_EN_MASK;

    return (raw & ~mask) | set;
}

uint32_t apple_gpio_build_set_value(uint32_t raw, int value)
{
    if (value)
        return raw | APPLE_GPIO_DATA_MASK;
    return raw & ~APPLE_GPIO_DATA_MASK;
}

uint32_t apple_gpio_build_set_peripheral(uint32_t raw, uint32_t function)
{
    /* Selecting an alternate function forces the input buffer on, so the
     * pad's live level (as driven by the peripheral) can be observed. */
    uint32_t mask = APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_INPUT_EN_MASK;
    uint32_t clamped = function & APPLE_GPIO_MAX_PERIPH;
    uint32_t set = (clamped << APPLE_GPIO_PERIPH_SHIFT) |
        APPLE_GPIO_INPUT_EN_MASK;

    return (raw & ~mask) | set;
}

uint32_t apple_gpio_build_set_pull(uint32_t raw, enum apple_gpio_pull pull)
{
    uint32_t clamped = (uint32_t)pull & APPLE_GPIO_MAX_PULL;

    return (raw & ~APPLE_GPIO_PULL_MASK) |
        (clamped << APPLE_GPIO_PULL_SHIFT);
}

uint32_t apple_gpio_build_configure_interrupt(uint32_t raw,
                                               enum apple_gpio_trigger trigger,
                                               uint32_t group)
{
    /*
     * Arm an interrupt-capable input in one read-modify-write: clear
     * PERIPH/DATA (same reasoning as configure_input), force the input
     * buffer on, select the trigger sensitivity, and route to the
     * requested group.
     */
    uint32_t mask = APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK |
        APPLE_GPIO_DATA_MASK | APPLE_GPIO_INPUT_EN_MASK |
        APPLE_GPIO_GROUP_MASK;
    uint32_t modeBits = (uint32_t)trigger &
        (APPLE_GPIO_MODE_MASK >> APPLE_GPIO_MODE_SHIFT);
    uint32_t groupBits = group & APPLE_GPIO_MAX_GROUP;
    uint32_t set = (modeBits << APPLE_GPIO_MODE_SHIFT) |
        APPLE_GPIO_INPUT_EN_MASK | (groupBits << APPLE_GPIO_GROUP_SHIFT);

    return (raw & ~mask) | set;
}

uint32_t apple_gpio_build_set_trigger(uint32_t raw,
                                       enum apple_gpio_trigger trigger)
{
    /* Re-arm (or disarm, with APPLE_GPIO_TRIGGER_NONE) without disturbing
     * the pin's group, peripheral select, or data bit. */
    uint32_t modeBits = (uint32_t)trigger &
        (APPLE_GPIO_MODE_MASK >> APPLE_GPIO_MODE_SHIFT);

    return (raw & ~APPLE_GPIO_MODE_MASK) |
        (modeBits << APPLE_GPIO_MODE_SHIFT);
}

uint32_t apple_gpio_build_mask_interrupt(uint32_t raw)
{
    return apple_gpio_build_set_trigger(raw, APPLE_GPIO_TRIGGER_NONE);
}

uint32_t apple_gpio_interrupt_status_offset(uint32_t pin, uint32_t group)
{
    return APPLE_GPIO_IRQ_STATUS_BASE +
        APPLE_GPIO_IRQ_GROUP_STRIDE * group +
        APPLE_GPIO_REG_STRIDE * (pin / APPLE_GPIO_PINS_PER_STATUS_WORD);
}

uint32_t apple_gpio_interrupt_mask(uint32_t pin)
{
    return 1u << (pin % APPLE_GPIO_PINS_PER_STATUS_WORD);
}

bool apple_gpio_interrupt_is_pending(uint32_t status_word, uint32_t pin)
{
    return (status_word & apple_gpio_interrupt_mask(pin)) != 0u;
}

uint32_t apple_gpio_interrupt_ack_value(uint32_t pin)
{
    /* Write-1-to-clear: the value to write is the same single-bit mask
     * used to test the pending bit. */
    return apple_gpio_interrupt_mask(pin);
}

bool apple_gpio_pin_is_valid(uint32_t pin, uint32_t pin_count)
{
    return pin_count != 0u && pin < pin_count;
}

bool apple_gpio_group_is_valid(uint32_t group)
{
    return group <= APPLE_GPIO_MAX_GROUP;
}

bool apple_gpio_peripheral_is_valid(uint32_t function)
{
    return function <= APPLE_GPIO_MAX_PERIPH;
}

bool apple_gpio_pull_is_valid(uint32_t pull)
{
    return pull <= APPLE_GPIO_MAX_PULL;
}
