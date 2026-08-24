/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#include "AppleKbdBacklightCore.h"

#include <stddef.h>

#define APPLE_KBL_NSEC_PER_SEC UINT64_C(1000000000)

/*
 * Legacy page contracts already emitted by Aurora Mu.  Keep address pairs
 * exact: a partial match is unsafe because the same PMGR base can have a
 * different FPWM leaf on another chip.  Other chips use the exact-register
 * contract handled below.
 */
static const APPLE_KBL_PLATFORM_LAYOUT apple_kbl_legacy_layouts[] = {
    /* M2 Pro/Max / T6020-T6022: fpwm0 below pmgr_east ps_sio. */
    { APPLE_KBL_T6020_FPWM0_BASE, APPLE_KBL_T6020_PMGR_EAST_BASE,
      APPLE_KBL_T6020_PMGR_EAST_BASE, APPLE_KBL_T6020_PS_SIO_OFFSET,
      APPLE_KBL_T6020_PS_FPWM0_OFFSET, true, false },
    /* M4 Pro/Max / T6040-T6041 (J614s/J616s): fpwm0 below ps_sio. */
    { UINT64_C(0x429040000), UINT64_C(0x502280000),
      UINT64_C(0x502280000), 0x120u, 0x138u, true, false },
};

bool apple_kbl_resource_layout(uint64_t pwm_base, uint32_t pwm_length,
                               uint64_t leaf_base, uint32_t leaf_length,
                               uint64_t parent_base, uint32_t parent_length,
                               APPLE_KBL_PLATFORM_LAYOUT *layout)
{
    size_t i;

    if (layout == NULL)
        return false;
    *layout = (APPLE_KBL_PLATFORM_LAYOUT){0};

    if (pwm_base == 0u || leaf_base == 0u ||
        pwm_length < APPLE_KBL_FPWM_ON_CYCLES + sizeof(uint32_t) ||
        leaf_length == 0u)
        return false;

    /* Generic exact-register contract: leaf first, optional parent second. */
    if (leaf_length == sizeof(uint32_t)) {
        if (!((parent_base == 0u && parent_length == 0u) ||
              (parent_base != 0u && parent_base != leaf_base &&
               parent_length == sizeof(uint32_t))))
            return false;
        layout->PwmBase = pwm_base;
        layout->LeafPsBase = leaf_base;
        layout->ParentPsBase = parent_base;
        layout->HasParent = parent_length != 0u;
        layout->ParentIsSeparateResource = layout->HasParent;
        return true;
    }

    /* A legacy page may not be combined with a separate parent resource. */
    if (parent_base != 0u || parent_length != 0u)
        return false;
    for (i = 0u;
         i < sizeof(apple_kbl_legacy_layouts) /
                 sizeof(apple_kbl_legacy_layouts[0]);
         i++) {
        if (apple_kbl_legacy_layouts[i].PwmBase == pwm_base &&
            apple_kbl_legacy_layouts[i].LeafPsBase == leaf_base &&
            leaf_length >= apple_kbl_legacy_layouts[i].LeafPsOffset +
                               sizeof(uint32_t)) {
            *layout = apple_kbl_legacy_layouts[i];
            return true;
        }
    }
    return false;
}

bool apple_kbl_duty_ns_for_brightness(uint32_t period_ns, uint32_t brightness,
                                      uint32_t max_brightness,
                                      uint32_t *duty_ns)
{
    uint64_t duty;

    if (duty_ns == NULL)
        return false;
    *duty_ns = 0u;
    if (period_ns == 0u || max_brightness == 0u ||
        brightness > max_brightness)
        return false;

    /* leds-pwm led_pwm_set(): duty = period * brightness; do_div(duty, max) */
    duty = (uint64_t)period_ns * brightness;
    duty /= max_brightness;
    *duty_ns = (uint32_t)duty;
    return true;
}

bool apple_kbl_cycles_for_brightness(uint64_t clock_hz, uint32_t period_ns,
                                     uint32_t brightness,
                                     uint32_t max_brightness,
                                     APPLE_KBL_CYCLES *cycles)
{
    uint32_t duty_ns;
    uint64_t on_cycles;
    uint64_t total_cycles;

    if (cycles == NULL)
        return false;
    cycles->OnCycles = 0u;
    cycles->OffCycles = 0u;

    /* pwm-apple probe guard: clkrate above NSEC_PER_SEC is rejected. */
    if (clock_hz == 0u || clock_hz > APPLE_KBL_NSEC_PER_SEC)
        return false;
    if (!apple_kbl_duty_ns_for_brightness(period_ns, brightness,
                                          max_brightness, &duty_ns))
        return false;

    /*
     * pwm-apple apple_pwm_apply():
     *   on  = clkrate * duty_cycle / NSEC_PER_SEC        (truncating)
     *   off = clkrate * period / NSEC_PER_SEC - on       (truncating)
     * clock_hz <= 1e9 (< 2^30) and the ns values are 32-bit, so the
     * products fit u64 with room to spare.
     */
    on_cycles = (clock_hz * duty_ns) / APPLE_KBL_NSEC_PER_SEC;
    total_cycles = (clock_hz * period_ns) / APPLE_KBL_NSEC_PER_SEC;
    if (total_cycles == 0u || total_cycles > UINT32_MAX)
        return false;

    cycles->OnCycles = (uint32_t)on_cycles;
    cycles->OffCycles = (uint32_t)(total_cycles - on_cycles);
    return true;
}

bool apple_kbl_brightness_from_cycles(uint32_t on_cycles, uint32_t off_cycles,
                                      uint32_t max_brightness,
                                      uint32_t *brightness)
{
    uint64_t total;
    uint64_t value;

    if (brightness == NULL)
        return false;
    *brightness = 0u;
    if (max_brightness == 0u)
        return false;
    total = (uint64_t)on_cycles + off_cycles;
    if (total == 0u)
        return false;

    /* Nearest brightness: round(on * max / total), clamped to max. */
    value = ((uint64_t)on_cycles * max_brightness + total / 2u) / total;
    if (value > max_brightness)
        value = max_brightness;
    *brightness = (uint32_t)value;
    return true;
}
