/* SPDX-License-Identifier: MIT */
#include "AppleSmcGpioCore.h"

/* Linux hex_asc: lowercase hex digits (include/linux/hex.h), the exact
 * table macsmc_gpio_key()'s hex_asc_hi/hex_asc_lo index. */
static const char hex_digits[16] = {
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
};

bool ntasi_smcgpio_pin_valid(uint32_t pin)
{
    return pin < NTASI_SMCGPIO_TOTAL_PINS;
}

bool ntasi_smcgpio_pin_allowed(uint32_t pin)
{
    if (!ntasi_smcgpio_pin_valid(pin))
        return false;
    return (NTASI_SMCGPIO_ALLOWED_MASK & (UINT64_C(1) << pin)) != 0;
}

int ntasi_smcgpio_key_for_pin(uint32_t pin, uint32_t *key)
{
    if (key == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *key = 0;
    if (!ntasi_smcgpio_pin_valid(pin))
        return NTASI_SMCGPIO_ERR_ARGUMENT;

    /* macsmc_gpio_key (gpio-macsmc.c:92-95):
     * base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset), with
     * base_key = _SMC_KEY("gP\0\0") (:254, :287). */
    *key = ((uint32_t)'g' << 24) | ((uint32_t)'P' << 16) |
           ((uint32_t)(uint8_t)hex_digits[(pin >> 4) & 0xFu] << 8) |
           (uint32_t)(uint8_t)hex_digits[pin & 0xFu];
    return NTASI_SMCGPIO_OK;
}

uint32_t ntasi_smcgpio_output_command(bool level)
{
    return NTASI_SMCGPIO_CMD_OUTPUT | (level ? UINT32_C(1) : UINT32_C(0));
}

bool ntasi_smcgpio_key_crosscheck(uint32_t pin, uint32_t independent_key)
{
    uint32_t algorithmic;

    if (ntasi_smcgpio_key_for_pin(pin, &algorithmic) != NTASI_SMCGPIO_OK)
        return false;
    return algorithmic == independent_key;
}

int ntasi_smcgpio_plan_mask_write(uint64_t set_mask,
                                  uint64_t clear_mask,
                                  uint64_t connected_mask,
                                  struct ntasi_smcgpio_op *ops,
                                  size_t capacity,
                                  size_t *count)
{
    uint64_t touched = set_mask | clear_mask;
    size_t emitted = 0;
    uint32_t pin;

    if (ops == NULL || count == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *count = 0;
    if (touched == 0)
        return NTASI_SMCGPIO_ERR_ARGUMENT;

    /* Refuse before planning anything: a request that names one bad pin
     * must not drive its good pins either. */
    if ((set_mask & clear_mask) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((touched & ~connected_mask) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((touched & ~NTASI_SMCGPIO_ALLOWED_MASK) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((connected_mask & ~NTASI_SMCGPIO_ALLOWED_MASK) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;

    for (pin = 0; pin < NTASI_SMCGPIO_TOTAL_PINS; ++pin) {
        uint64_t bit = UINT64_C(1) << pin;

        if ((touched & bit) == 0)
            continue;
        if (emitted == capacity)
            return NTASI_SMCGPIO_ERR_ARGUMENT;
        ops[emitted].pin = (uint8_t)pin;
        ops[emitted].level = (set_mask & bit) != 0;
        emitted++;
    }
    *count = emitted;
    return NTASI_SMCGPIO_OK;
}
