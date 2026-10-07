/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_GPIO_CORE_H
#define NTASI_APPLE_SMC_GPIO_CORE_H

/*
 * SMC GPIO pin/key policy core, host-testable seam.
 *
 * Models exactly the write path of the Asahi Linux SMC GPIO driver,
 * drivers/gpio/gpio-macsmc.c at linux-asahi commit
 * 030248d39b401c94695c9f7df2fed630d35120cd:
 *
 *  - the pin namespace is 64 entries (MAX_GPIO, gpio-macsmc.c:17;
 *    gc.ngpio = MAX_GPIO, :279);
 *  - SMC pin `n` maps to key base | ASCII-hex(n): macsmc_gpio_key()
 *    (:92-95) is `base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset)`
 *    with lowercase hex digits, and the base key for "apple,smc-gpio"
 *    (:296) is _SMC_KEY("gP\0\0") (:254, :287) -- so pin 25 = "gP19" and
 *    pin 26 = "gP1a". (An "apple,smc-low-gpio" variant with base "gp"
 *    exists at :291/:300; the J414s smc_gpio node is plain apple,smc-gpio,
 *    t602x-die0.dtsi:337-341, so this core implements only the "gP" base
 *    and any other namespace must be refused, not remapped.);
 *  - an output write is smc_write_u32(key, CMD_OUTPUT | value) with
 *    CMD_OUTPUT = 1 << 24 and value 0/1 (macsmc_gpio_set, :187-198;
 *    CMD_OUTPUT, :30).
 *
 * Policy, deliberately stricter than the Linux chip driver:
 *
 *  - Only the two published reset pins are servable. J414s uses other SMC
 *    GPIOs for unrelated power rails -- pin 22 is a PCIe port pwren
 *    (t602x-j414-j416.dtsi:101) -- and driving one by accident would cut
 *    power to live hardware. The consumer contract only ever publishes
 *    GpioIo connections for pin 25 (afe-reset) and pin 26 (stm-reset)
 *    (t602x-j414-j416.dtsi:125-126), so everything else is refused.
 *  - The algorithmic map can be cross-checked against a live-ADT
 *    function-* property key; a disagreement refuses the pin rather than
 *    trusting either source (drivers/AppleSmcGpio/README.md).
 *
 * No MMIO/UEFI/WDK dependencies: the KMDF miniport supplies the SMC write
 * itself.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* gpio-macsmc.c:17 (MAX_GPIO), :279 (gc.ngpio = MAX_GPIO). */
#define NTASI_SMCGPIO_TOTAL_PINS 64u

/* gpio-macsmc.c:30. */
#define NTASI_SMCGPIO_CMD_OUTPUT (UINT32_C(1) << 24)

/* t602x-j414-j416.dtsi:125-126 (the only published consumers). */
#define NTASI_SMCGPIO_PIN_AFE_RESET 25u
#define NTASI_SMCGPIO_PIN_STM_RESET 26u

#define NTASI_SMCGPIO_ALLOWED_MASK \
    ((UINT64_C(1) << NTASI_SMCGPIO_PIN_AFE_RESET) | \
     (UINT64_C(1) << NTASI_SMCGPIO_PIN_STM_RESET))

enum ntasi_smcgpio_result {
    NTASI_SMCGPIO_OK = 0,
    NTASI_SMCGPIO_ERR_ARGUMENT = -1,
    NTASI_SMCGPIO_ERR_REFUSED = -2,
};

/* pin < NTASI_SMCGPIO_TOTAL_PINS. */
bool ntasi_smcgpio_pin_valid(uint32_t pin);

/* pin is one of the two published reset pins. */
bool ntasi_smcgpio_pin_allowed(uint32_t pin);

/*
 * The algorithmic "gP%02x" key for `pin`, as the same big-endian u32
 * encoding AppleSmcCore's key codec uses. Fails (ERR_ARGUMENT) for pins
 * outside the 64-entry namespace.
 */
int ntasi_smcgpio_key_for_pin(uint32_t pin, uint32_t *key);

/* CMD_OUTPUT | value (macsmc_gpio_set, gpio-macsmc.c:187-198). */
uint32_t ntasi_smcgpio_output_command(bool level);

/*
 * Cross-check the algorithmic key against an independently sourced key
 * (the live ADT function-* property once hardware captures exist). True
 * only if both agree; any disagreement must refuse the pin.
 */
bool ntasi_smcgpio_key_crosscheck(uint32_t pin, uint32_t independent_key);

/* One planned SMC write. */
struct ntasi_smcgpio_op {
    uint8_t pin;
    bool level;
};

/*
 * Translate a GpioClx masked write (SetMask = drive high, ClearMask =
 * drive low) into an ordered list of per-pin SMC writes. Fails closed
 * (ERR_REFUSED) if the masks overlap, name a pin that is not currently
 * connected, or name a pin outside the allow-list; a refused plan emits
 * no operations at all. Ops are emitted in ascending pin order, and for a
 * given pin the level is unambiguous.
 */
int ntasi_smcgpio_plan_mask_write(uint64_t set_mask,
                                  uint64_t clear_mask,
                                  uint64_t connected_mask,
                                  struct ntasi_smcgpio_op *ops,
                                  size_t capacity,
                                  size_t *count);

#endif
