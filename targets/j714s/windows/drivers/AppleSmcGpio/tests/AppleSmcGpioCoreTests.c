/* SPDX-License-Identifier: MIT */
#include "../AppleSmcGpioCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-smc-gpio: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t key4(const char *name)
{
    return ((uint32_t)(uint8_t)name[0] << 24) |
           ((uint32_t)(uint8_t)name[1] << 16) |
           ((uint32_t)(uint8_t)name[2] << 8) | (uint32_t)(uint8_t)name[3];
}

/* macsmc_gpio_key (gpio-macsmc.c:92-95) with the "gP" base (:254, :287):
 * lowercase ASCII hex of the pin ORed into the low key bytes. */
static void test_key_map(void)
{
    uint32_t key;

    check(ntasi_smcgpio_key_for_pin(25, &key) == NTASI_SMCGPIO_OK,
          "pin 25 has a key");
    check(key == key4("gP19"), "pin 25 -> gP19");
    check(key == 0x67503139u, "gP19 literal");

    check(ntasi_smcgpio_key_for_pin(26, &key) == NTASI_SMCGPIO_OK,
          "pin 26 has a key");
    check(key == key4("gP1a"), "pin 26 -> gP1a (lowercase hex)");
    check(key == 0x67503161u, "gP1a literal");

    check(ntasi_smcgpio_key_for_pin(0, &key) == NTASI_SMCGPIO_OK &&
              key == key4("gP00"),
          "pin 0 -> gP00");
    check(ntasi_smcgpio_key_for_pin(63, &key) == NTASI_SMCGPIO_OK &&
              key == key4("gP3f"),
          "pin 63 -> gP3f");

    /* The namespace is 64 pins (MAX_GPIO, gpio-macsmc.c:17, :279). */
    check(ntasi_smcgpio_key_for_pin(64, &key) ==
              NTASI_SMCGPIO_ERR_ARGUMENT && key == 0,
          "pin 64 outside the namespace");
    check(ntasi_smcgpio_key_for_pin(UINT32_C(0xFFFFFFFF), &key) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "huge pin refused");
}

/* CMD_OUTPUT | value (gpio-macsmc.c:30, :187-198). */
static void test_output_command(void)
{
    check(NTASI_SMCGPIO_CMD_OUTPUT == 0x01000000u, "CMD_OUTPUT literal");
    check(ntasi_smcgpio_output_command(true) == 0x01000001u,
          "assert command CMD_OUTPUT|1");
    check(ntasi_smcgpio_output_command(false) == 0x01000000u,
          "deassert command CMD_OUTPUT|0");
}

static void test_allow_list(void)
{
    uint32_t pin;

    for (pin = 0; pin < NTASI_SMCGPIO_TOTAL_PINS; ++pin) {
        int expected = (pin == NTASI_SMCGPIO_PIN_AFE_RESET ||
                        pin == NTASI_SMCGPIO_PIN_STM_RESET);

        check(ntasi_smcgpio_pin_allowed(pin) == (expected != 0),
              "only the two published reset pins are allowed");
    }
    /* Pin 22 is PCIe port power (t602x-j414-j416.dtsi:101): driving it
     * would cut power to live hardware. It must stay refused. */
    check(!ntasi_smcgpio_pin_allowed(22), "PCIe pwren pin 22 refused");
    check(!ntasi_smcgpio_pin_allowed(64), "out-of-range pin not allowed");
}

static void test_crosscheck(void)
{
    check(ntasi_smcgpio_key_crosscheck(25, 0x67503139u),
          "matching ADT key accepted for pin 25");
    check(ntasi_smcgpio_key_crosscheck(26, 0x67503161u),
          "matching ADT key accepted for pin 26");
    /* Uppercase hex, the low-gpio "gp" base, or any other disagreement
     * refuses the pin instead of trusting either side. */
    check(!ntasi_smcgpio_key_crosscheck(26, key4("gP1A")),
          "uppercase hex variant refused");
    check(!ntasi_smcgpio_key_crosscheck(25, key4("gp19")),
          "smc-low-gpio base refused");
    check(!ntasi_smcgpio_key_crosscheck(64, key4("gP40")),
          "out-of-range pin never cross-checks");
}

static void test_mask_planning(void)
{
    struct ntasi_smcgpio_op ops[4];
    size_t count;
    uint64_t connected = NTASI_SMCGPIO_ALLOWED_MASK;

    /* The consumer's real requests: one pin asserted, then deasserted
     * (AppleMtpHid writes value 1 then value 0 through each single-pin
     * connection). */
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25, 0, connected,
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_OK,
          "assert plan succeeds");
    check(count == 1 && ops[0].pin == 25 && ops[0].level,
          "assert plan drives pin 25 high");
    check(ntasi_smcgpio_plan_mask_write(0, UINT64_C(1) << 26, connected,
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_OK,
          "deassert plan succeeds");
    check(count == 1 && ops[0].pin == 26 && !ops[0].level,
          "deassert plan drives pin 26 low");

    /* Both pins in one request, ascending order. */
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 26,
                                        UINT64_C(1) << 25, connected, ops, 4,
                                        &count) == NTASI_SMCGPIO_OK,
          "two-pin plan succeeds");
    check(count == 2 && ops[0].pin == 25 && !ops[0].level &&
              ops[1].pin == 26 && ops[1].level,
          "two-pin plan ordered ascending with per-pin levels");

    /* Fail-closed refusals; each must emit zero operations. */
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25,
                                        UINT64_C(1) << 25, connected, ops, 4,
                                        &count) == NTASI_SMCGPIO_ERR_REFUSED &&
              count == 0,
          "overlapping set/clear refused");
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 22, 0, connected,
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "unpublished pin 22 refused");
    check(ntasi_smcgpio_plan_mask_write(
              (UINT64_C(1) << 25) | (UINT64_C(1) << 22), 0, connected, ops,
              4, &count) == NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "a request naming one bad pin drives none of its pins");
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25, 0,
                                        UINT64_C(1) << 26, ops, 4,
                                        &count) ==
              NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "unconnected pin refused");
    check(ntasi_smcgpio_plan_mask_write(UINT64_C(1) << 25, 0,
                                        connected | (UINT64_C(1) << 22),
                                        ops, 4, &count) ==
              NTASI_SMCGPIO_ERR_REFUSED && count == 0,
          "corrupt connected mask outside the allow-list refused");
    check(ntasi_smcgpio_plan_mask_write(0, 0, connected, ops, 4, &count) ==
              NTASI_SMCGPIO_ERR_ARGUMENT,
          "empty request rejected");
    check(ntasi_smcgpio_plan_mask_write(
              (UINT64_C(1) << 25) | (UINT64_C(1) << 26), 0, connected, ops,
              1, &count) == NTASI_SMCGPIO_ERR_ARGUMENT,
          "insufficient capacity rejected");
}

int main(void)
{
    test_key_map();
    test_output_command();
    test_allow_list();
    test_crosscheck();
    test_mask_planning();
    printf("AppleSmcGpioCore: pin/key policy contract passed\n");
    return 0;
}
