/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#include "../AppleKbdBacklightCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-kbd-backlight: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_register_contract(void)
{
    /* pwm-apple.c lines 23-32, byte for byte. */
    check(APPLE_KBL_FPWM_CTRL == 0x00u, "CTRL offset");
    check(APPLE_KBL_FPWM_OFF_CYCLES == 0x18u, "OFF_CYCLES offset");
    check(APPLE_KBL_FPWM_ON_CYCLES == 0x1cu, "ON_CYCLES offset");
    check(APPLE_KBL_FPWM_CTRL_ENABLE == 0x0001u, "ENABLE bit");
    check(APPLE_KBL_FPWM_CTRL_MODE == 0x0004u, "MODE bit");
    check(APPLE_KBL_FPWM_CTRL_UPDATE == 0x0020u, "UPDATE bit");
    check(APPLE_KBL_FPWM_CTRL_TRIGGER == 0x0200u, "TRIGGER bit");
    check(APPLE_KBL_FPWM_CTRL_INVERT == 0x0400u, "INVERT bit");
    check(APPLE_KBL_FPWM_CTRL_OUTPUT_ENABLE == 0x4000u, "OUTPUT_ENABLE bit");
    /* apple_pwm_apply() writes exactly ENABLE|OUTPUT_ENABLE|UPDATE. */
    check(APPLE_KBL_FPWM_CTRL_RUN == 0x4021u, "RUN control word");
    check(APPLE_KBL_FPWM_CTRL_STOP == 0u, "STOP control word");
}

static void test_platform_contract(void)
{
    APPLE_KBL_PLATFORM_LAYOUT layout;

    /* t602x-die0.dtsi fpwm0, t602x-dieX.dtsi pmgr_east, t602x-pmgr.dtsi
     * ps_sio/ps_fpwm0, t600x-j314-j316.dtsi led-controller. */
    check(APPLE_KBL_T6020_FPWM0_BASE == 0x39B030000ull, "fpwm0 base");
    check(APPLE_KBL_T6020_FPWM_SIZE == 0x4000u, "fpwm0 size");
    check(APPLE_KBL_T6020_PMGR_EAST_BASE == 0x290280000ull, "pmgr_east base");
    check(APPLE_KBL_T6020_PS_SIO_OFFSET == 0x1c0u, "ps_sio offset");
    check(APPLE_KBL_T6020_PS_FPWM0_OFFSET == 0x1e8u, "ps_fpwm0 offset");
    check(APPLE_KBL_FPWM_SIZE == 0x4000u, "common fpwm size");
    check(APPLE_KBL_PMGR_PS_WINDOW == 0x1000u, "common PMGR window");

    check(apple_kbl_resource_layout(
              0x39b030000ull, 0x4000u, 0x290280000ull, 0x1000u,
              0u, 0u, &layout),
          "legacy J414s page resolves");
    check(layout.PwmBase == 0x39b030000ull &&
              layout.LeafPsBase == 0x290280000ull &&
              layout.ParentPsBase == 0x290280000ull &&
              layout.ParentPsOffset == 0x1c0u &&
              layout.LeafPsOffset == 0x1e8u && layout.HasParent &&
              !layout.ParentIsSeparateResource,
          "legacy J414s layout is exact");

    check(apple_kbl_resource_layout(
              0x429040000ull, 0x4000u, 0x502280000ull, 0x1000u,
              0u, 0u, &layout),
          "legacy M4 Pro page resolves");
    check(layout.ParentPsOffset == 0x120u &&
              layout.LeafPsOffset == 0x138u && layout.HasParent,
          "M4 Pro PMGR offsets are selected");

    check(apple_kbl_resource_layout(
              0x235044000ull, 0x4000u, 0x23b7001e0ull, 4u,
              0u, 0u, &layout),
          "exact leaf-only resources resolve");
    check(layout.LeafPsBase == 0x23b7001e0ull &&
              layout.LeafPsOffset == 0u && !layout.HasParent,
          "exact leaf needs no hardcoded offset");

    check(apple_kbl_resource_layout(
              0x235044000ull, 0x4000u, 0x23b7001d0ull, 4u,
              0x23b7001b8ull, 4u, &layout),
          "exact leaf-plus-parent resources resolve");
    check(layout.LeafPsOffset == 0u && layout.ParentPsOffset == 0u &&
              layout.HasParent && layout.ParentIsSeparateResource,
          "exact parent needs no hardcoded offset");

    /* T8103 and T8112 share the same FPWM/PMGR page bases but use different
     * leaf offsets.  A generic page contract cannot identify either safely. */
    check(!apple_kbl_resource_layout(
              0x235044000ull, 0x4000u, 0x23b700000ull, 0x1000u,
              0u, 0u, &layout),
          "ambiguous M1/M2 page contract rejected");
    check(!apple_kbl_resource_layout(
              0x39b030000ull, 0x4000u, 0x502280000ull, 0x1000u,
              0u, 0u, &layout),
          "cross-chip address pair rejected");
    check(layout.PwmBase == 0u && layout.LeafPsBase == 0u &&
              layout.ParentPsBase == 0u &&
              layout.ParentPsOffset == 0u && layout.LeafPsOffset == 0u &&
              !layout.HasParent && !layout.ParentIsSeparateResource,
          "unknown pair clears output");
    check(!apple_kbl_resource_layout(
              0x429040000ull, 0x1cu, 0x502280138ull, 4u,
              0u, 0u, &layout),
          "short PWM resource rejected");
    check(!apple_kbl_resource_layout(
              0x429040000ull, 0x4000u, 0x502280138ull, 4u,
              0x502280120ull, 8u, &layout),
          "non-register parent resource rejected");
    check(!apple_kbl_resource_layout(
              0x429040000ull, 0x4000u, 0x502280138ull, 4u,
              0x502280138ull, 4u, &layout),
          "leaf cannot also be its own parent");
    check(!apple_kbl_resource_layout(
              0x429040000ull, 0x4000u, 0x502280138ull, 4u,
              0u, 0u, NULL),
          "NULL layout rejected");
    check(APPLE_KBL_CLOCK_HZ == 24000000u, "24 MHz clkref");
    check(APPLE_KBL_PERIOD_NS == 40000u, "40000 ns period");
    check(APPLE_KBL_MAX_BRIGHTNESS == 255u, "max brightness");
    /* 24 MHz * 40 us = 960 cycles; the live Mac ADT kbd-backlight node
     * shows the same total (high-period 4 + low-period 956). */
    check(APPLE_KBL_TOTAL_CYCLES == 960u, "total cycles");
}

static void test_duty(void)
{
    uint32_t duty = 0xdeadu;

    check(apple_kbl_duty_ns_for_brightness(40000u, 0u, 255u, &duty) &&
              duty == 0u,
          "duty b=0");
    check(apple_kbl_duty_ns_for_brightness(40000u, 1u, 255u, &duty) &&
              duty == 156u,
          "duty b=1 truncates like leds-pwm");
    check(apple_kbl_duty_ns_for_brightness(40000u, 128u, 255u, &duty) &&
              duty == 20078u,
          "duty b=128");
    check(apple_kbl_duty_ns_for_brightness(40000u, 255u, 255u, &duty) &&
              duty == 40000u,
          "duty b=max is full period");
    check(!apple_kbl_duty_ns_for_brightness(0u, 1u, 255u, &duty),
          "zero period rejected");
    check(!apple_kbl_duty_ns_for_brightness(40000u, 1u, 0u, &duty),
          "zero max rejected");
    check(!apple_kbl_duty_ns_for_brightness(40000u, 256u, 255u, &duty),
          "brightness above max rejected");
    check(!apple_kbl_duty_ns_for_brightness(40000u, 1u, 255u, NULL),
          "NULL out rejected");
}

static void test_cycles_j414s_vectors(void)
{
    APPLE_KBL_CYCLES c;

    check(apple_kbl_cycles_for_brightness(24000000u, 40000u, 0u, 255u, &c) &&
              c.OnCycles == 0u && c.OffCycles == 960u,
          "b=0 -> 0/960");
    check(apple_kbl_cycles_for_brightness(24000000u, 40000u, 1u, 255u, &c) &&
              c.OnCycles == 3u && c.OffCycles == 957u,
          "b=1 -> 3/957");
    check(apple_kbl_cycles_for_brightness(24000000u, 40000u, 128u, 255u, &c) &&
              c.OnCycles == 481u && c.OffCycles == 479u,
          "b=128 -> 481/479");
    check(apple_kbl_cycles_for_brightness(24000000u, 40000u, 254u, 255u, &c) &&
              c.OnCycles == 956u && c.OffCycles == 4u,
          "b=254 -> 956/4");
    check(apple_kbl_cycles_for_brightness(24000000u, 40000u, 255u, 255u, &c) &&
              c.OnCycles == 960u && c.OffCycles == 0u,
          "b=255 -> 960/0 (constant on)");
}

static void test_cycles_guards(void)
{
    APPLE_KBL_CYCLES c;

    check(!apple_kbl_cycles_for_brightness(0u, 40000u, 1u, 255u, &c),
          "zero clock rejected");
    check(!apple_kbl_cycles_for_brightness(1000000001u, 40000u, 1u, 255u, &c),
          "clock above 1 GHz rejected (pwm-apple probe guard)");
    check(!apple_kbl_cycles_for_brightness(24000000u, 0u, 1u, 255u, &c),
          "zero period rejected");
    check(!apple_kbl_cycles_for_brightness(24000000u, 40000u, 256u, 255u, &c),
          "brightness above max rejected");
    check(!apple_kbl_cycles_for_brightness(100u, 40000u, 1u, 255u, &c),
          "sub-cycle period rejected");
    check(!apple_kbl_cycles_for_brightness(24000000u, 40000u, 1u, 255u, NULL),
          "NULL out rejected");
    /* A non-J414s sanity vector: 100 MHz, 10 us period, half brightness. */
    check(apple_kbl_cycles_for_brightness(100000000u, 10000u, 1u, 2u, &c) &&
              c.OnCycles == 500u && c.OffCycles == 500u,
          "generic half duty");
}

static void test_round_trip_and_monotonic(void)
{
    APPLE_KBL_CYCLES c;
    uint32_t previous_on = 0u;
    uint32_t brightness;
    uint32_t decoded;

    for (brightness = 0u; brightness <= APPLE_KBL_MAX_BRIGHTNESS;
         brightness++) {
        check(apple_kbl_cycles_for_brightness(
                  APPLE_KBL_CLOCK_HZ, APPLE_KBL_PERIOD_NS, brightness,
                  APPLE_KBL_MAX_BRIGHTNESS, &c),
              "cycles computable for every brightness");
        check(c.OnCycles + c.OffCycles == APPLE_KBL_TOTAL_CYCLES,
              "period is invariant");
        check(c.OnCycles >= previous_on, "duty is monotonic");
        previous_on = c.OnCycles;
        check(apple_kbl_brightness_from_cycles(
                  c.OnCycles, c.OffCycles, APPLE_KBL_MAX_BRIGHTNESS,
                  &decoded) &&
                  decoded == brightness,
              "get-state round trip is exact");
    }
}

static void test_brightness_from_cycles_guards(void)
{
    uint32_t brightness = 0xdeadu;

    check(!apple_kbl_brightness_from_cycles(0u, 0u, 255u, &brightness),
          "empty period rejected");
    check(!apple_kbl_brightness_from_cycles(1u, 1u, 0u, &brightness),
          "zero max rejected");
    check(!apple_kbl_brightness_from_cycles(1u, 1u, 255u, NULL),
          "NULL out rejected");
    /* macOS's own resting point (high 4 / low 956) decodes to b=1. */
    check(apple_kbl_brightness_from_cycles(4u, 956u, 255u, &brightness) &&
              brightness == 1u,
          "macOS ADT resting duty decodes");
    /* Saturation above a full period clamps. */
    check(apple_kbl_brightness_from_cycles(4000000000u, 0u, 255u,
                                           &brightness) &&
              brightness == 255u,
          "full-on clamps to max");
}

int main(void)
{
    test_register_contract();
    test_platform_contract();
    test_duty();
    test_cycles_j414s_vectors();
    test_cycles_guards();
    test_round_trip_and_monotonic();
    test_brightness_from_cycles_guards();
    printf("apple-kbd-backlight: FPWM brightness contract passed\n");
    return 0;
}
