/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleGpioCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-gpio: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_pin_offset(void)
{
    check(apple_gpio_pin_offset(0) == 0u, "pin 0 offset");
    check(apple_gpio_pin_offset(1) == 4u, "pin 1 offset");
    check(apple_gpio_pin_offset(194) == 776u, "pin 194 offset");
}

static void test_decode(void)
{
    struct apple_gpio_pin_state state;
    /* MODE=Output(1)<<1 | DATA=1 | PERIPH=2<<5 | PULL=3<<7 |
     * INPUT_EN | DRIVE_LO=1<<10 | SCHMITT | GROUP=5<<16 | LOCK |
     * DRIVE_HI=2<<22 */
    uint32_t raw = (1u << 1) | 1u | (2u << 5) | (3u << 7) | (1u << 9) |
        (1u << 10) | (1u << 15) | (5u << 16) | (1u << 21) | (2u << 22);

    apple_gpio_decode(raw, &state);
    check(state.raw == raw, "decode preserves raw");
    check(state.data == 1u, "decode data");
    check(state.mode == APPLE_GPIO_MODE_OUTPUT, "decode mode");
    check(state.peripheral == 2u, "decode peripheral");
    check(state.pull == APPLE_GPIO_PULL_UP, "decode pull");
    check(state.input_enabled, "decode input_enabled");
    check(state.drive_strength == ((2u << 2) | 1u), "decode drive_strength");
    check(state.schmitt_enabled, "decode schmitt_enabled");
    check(state.group == 5u, "decode group");
    check(state.locked, "decode locked");

    /* NULL out must not crash. */
    apple_gpio_decode(raw, NULL);
}

static void test_configure_output(void)
{
    /* Preserve PULL/INPUT_EN-irrelevant bits/DRIVE/SCHMITT/GROUP/LOCK. */
    uint32_t preserved = (3u << 7) | (1u << 15) | (5u << 16) | (1u << 21);
    uint32_t raw = preserved | (3u << 5) /* PERIPH=3 */ |
        ((uint32_t)APPLE_GPIO_MODE_INPUT_IRQ_OFF << 1);

    uint32_t out = apple_gpio_build_configure_output(raw, 1);

    check((out & APPLE_GPIO_PERIPH_MASK) == 0u,
          "configure_output clears PERIPH");
    check(((out & APPLE_GPIO_MODE_MASK) >> APPLE_GPIO_MODE_SHIFT) ==
              APPLE_GPIO_MODE_OUTPUT,
          "configure_output sets MODE=Output");
    check((out & APPLE_GPIO_DATA_MASK) == 1u, "configure_output sets DATA=1");
    check((out & ~(APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK |
                   APPLE_GPIO_DATA_MASK)) == preserved,
          "configure_output preserves other fields");

    out = apple_gpio_build_configure_output(raw, 0);
    check((out & APPLE_GPIO_DATA_MASK) == 0u, "configure_output sets DATA=0");
}

static void test_configure_input(void)
{
    uint32_t preserved = (2u << 16) | (1u << 15);
    uint32_t raw = preserved | (2u << 5) /* PERIPH=2 */ | 1u /* DATA=1 */ |
        ((uint32_t)APPLE_GPIO_MODE_OUTPUT << 1);

    uint32_t out = apple_gpio_build_configure_input(raw);

    check((out & APPLE_GPIO_PERIPH_MASK) == 0u,
          "configure_input clears PERIPH");
    check((out & APPLE_GPIO_DATA_MASK) == 0u, "configure_input clears DATA");
    check(((out & APPLE_GPIO_MODE_MASK) >> APPLE_GPIO_MODE_SHIFT) ==
              APPLE_GPIO_MODE_INPUT_IRQ_OFF,
          "configure_input sets MODE=input-irq-off");
    check((out & APPLE_GPIO_INPUT_EN_MASK) != 0u,
          "configure_input sets INPUT_EN");
    check((out & ~(APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK |
                   APPLE_GPIO_DATA_MASK | APPLE_GPIO_INPUT_EN_MASK)) ==
              preserved,
          "configure_input preserves other fields");
}

static void test_set_value(void)
{
    uint32_t raw = (uint32_t)APPLE_GPIO_MODE_OUTPUT << 1;

    check((apple_gpio_build_set_value(raw, 1) & APPLE_GPIO_DATA_MASK) == 1u,
          "set_value(1)");
    check((apple_gpio_build_set_value(raw | 1u, 0) & APPLE_GPIO_DATA_MASK) ==
              0u,
          "set_value(0)");
    /* Only DATA is touched. */
    check((apple_gpio_build_set_value(raw, 1) & ~APPLE_GPIO_DATA_MASK) ==
              raw,
          "set_value only touches DATA");
}

static void test_set_peripheral(void)
{
    uint32_t raw = (5u << 16); /* GROUP=5, everything else 0 */
    uint32_t out = apple_gpio_build_set_peripheral(raw, 2u);

    check(((out & APPLE_GPIO_PERIPH_MASK) >> APPLE_GPIO_PERIPH_SHIFT) == 2u,
          "set_peripheral sets PERIPH");
    check((out & APPLE_GPIO_INPUT_EN_MASK) != 0u,
          "set_peripheral forces INPUT_EN");
    check((out & APPLE_GPIO_GROUP_MASK) == (5u << 16),
          "set_peripheral preserves GROUP");

    /* Out-of-range function is masked to the 2-bit field, not corrupting
     * PULL. */
    out = apple_gpio_build_set_peripheral(0u, 0xFFu);
    check(((out & APPLE_GPIO_PERIPH_MASK) >> APPLE_GPIO_PERIPH_SHIFT) == 3u,
          "set_peripheral clamps out-of-range function to 2 bits");
    check((out & APPLE_GPIO_PULL_MASK) == 0u,
          "set_peripheral does not bleed into PULL");
}

static void test_set_pull(void)
{
    uint32_t raw = APPLE_GPIO_INPUT_EN_MASK;
    uint32_t out = apple_gpio_build_set_pull(raw, APPLE_GPIO_PULL_UP);

    check(((out & APPLE_GPIO_PULL_MASK) >> APPLE_GPIO_PULL_SHIFT) == 3u,
          "set_pull sets PULL");
    check((out & APPLE_GPIO_INPUT_EN_MASK) != 0u,
          "set_pull preserves INPUT_EN");
}

static void test_configure_interrupt(void)
{
    /* Mirrors AppleSpi3Diag's nub pin 6, group 0, level-low usage. */
    uint32_t raw = (3u << 5) /* stray PERIPH */ | 1u /* stray DATA */;
    uint32_t out = apple_gpio_build_configure_interrupt(
        raw, APPLE_GPIO_TRIGGER_LEVEL_LOW, 0u);

    check((out & APPLE_GPIO_PERIPH_MASK) == 0u,
          "configure_interrupt clears PERIPH");
    check((out & APPLE_GPIO_DATA_MASK) == 0u,
          "configure_interrupt clears DATA");
    check(((out & APPLE_GPIO_MODE_MASK) >> APPLE_GPIO_MODE_SHIFT) ==
              APPLE_GPIO_MODE_INPUT_IRQ_LOW,
          "configure_interrupt sets MODE=level-low");
    check((out & APPLE_GPIO_INPUT_EN_MASK) != 0u,
          "configure_interrupt sets INPUT_EN");
    check(((out & APPLE_GPIO_GROUP_MASK) >> APPLE_GPIO_GROUP_SHIFT) == 0u,
          "configure_interrupt sets GROUP=0");

    out = apple_gpio_build_configure_interrupt(
        0u, APPLE_GPIO_TRIGGER_EDGE_RISING, 38u /* out of range, masked */);
    check(((out & APPLE_GPIO_GROUP_MASK) >> APPLE_GPIO_GROUP_SHIFT) ==
              (38u & APPLE_GPIO_MAX_GROUP),
          "configure_interrupt clamps group to 3 bits");
}

static void test_set_trigger_and_mask(void)
{
    uint32_t raw = (5u << 16) /* GROUP=5 */ |
        ((uint32_t)APPLE_GPIO_MODE_INPUT_IRQ_LOW << 1) |
        APPLE_GPIO_INPUT_EN_MASK;

    uint32_t masked = apple_gpio_build_mask_interrupt(raw);
    check(((masked & APPLE_GPIO_MODE_MASK) >> APPLE_GPIO_MODE_SHIFT) ==
              APPLE_GPIO_MODE_INPUT_IRQ_OFF,
          "mask_interrupt sets MODE=input-irq-off");
    check((masked & APPLE_GPIO_GROUP_MASK) == (5u << 16),
          "mask_interrupt preserves GROUP");
    check((masked & APPLE_GPIO_INPUT_EN_MASK) != 0u,
          "mask_interrupt preserves INPUT_EN");

    uint32_t rearmed =
        apple_gpio_build_set_trigger(masked, APPLE_GPIO_TRIGGER_LEVEL_LOW);
    check(((rearmed & APPLE_GPIO_MODE_MASK) >> APPLE_GPIO_MODE_SHIFT) ==
              APPLE_GPIO_MODE_INPUT_IRQ_LOW,
          "set_trigger rearms MODE=level-low");
}

static void test_interrupt_status_addressing(void)
{
    check(apple_gpio_interrupt_status_offset(6, 0) == 0x800u,
          "group 0 pin 6 status offset");
    check(apple_gpio_interrupt_status_offset(38, 2) == 0x884u,
          "group 2 pin 38 status offset (0x800 + 0x80 + 0x4)");
    check(apple_gpio_interrupt_status_offset(0, 1) == 0x840u,
          "group 1 pin 0 status offset");

    check(apple_gpio_interrupt_mask(6) == (1u << 6), "pin 6 mask");
    check(apple_gpio_interrupt_mask(38) == (1u << 6),
          "pin 38 mask wraps to bit 6 of its word");

    check(apple_gpio_interrupt_is_pending(1u << 6, 6), "pin 6 pending");
    check(!apple_gpio_interrupt_is_pending(0u, 6), "pin 6 not pending");
    check(apple_gpio_interrupt_ack_value(6) == (1u << 6), "pin 6 ack value");
}

static void test_validity(void)
{
    check(apple_gpio_pin_is_valid(0, 212), "pin 0 valid in 212-pin block");
    check(apple_gpio_pin_is_valid(211, 212), "pin 211 valid in 212-pin block");
    check(!apple_gpio_pin_is_valid(212, 212), "pin 212 invalid (off by one)");
    check(!apple_gpio_pin_is_valid(0, 0), "pin count 0 -> always invalid");

    check(apple_gpio_group_is_valid(0), "group 0 valid");
    check(apple_gpio_group_is_valid(7), "group 7 valid (3-bit max)");
    check(!apple_gpio_group_is_valid(8), "group 8 invalid");

    check(apple_gpio_peripheral_is_valid(0), "peripheral 0 valid");
    check(apple_gpio_peripheral_is_valid(3), "peripheral 3 valid (2-bit max)");
    check(!apple_gpio_peripheral_is_valid(4), "peripheral 4 invalid");

    check(apple_gpio_pull_is_valid(0), "pull 0 valid");
    check(apple_gpio_pull_is_valid(3), "pull 3 valid (2-bit max)");
    check(!apple_gpio_pull_is_valid(4), "pull 4 invalid");
}

int main(void)
{
    test_pin_offset();
    test_decode();
    test_configure_output();
    test_configure_input();
    test_set_value();
    test_set_peripheral();
    test_set_pull();
    test_configure_interrupt();
    test_set_trigger_and_mask();
    test_interrupt_status_addressing();
    test_validity();
    printf("apple-gpio: register field-encode/decode contract passed\n");
    return 0;
}
