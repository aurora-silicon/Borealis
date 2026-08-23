/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the ACIO bring-up state machine.
 *
 * The properties worth pinning here are ordering properties, because the
 * failure mode for getting them wrong is not a wrong answer -- it is a
 * synchronous external abort that reboots the machine before it can report
 * anything. A fake register file lets every one of them be checked without
 * spending a boot.
 */

#include "../AppleUsb4AcioCore.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failures;

#define CHECK(condition, ...)                                                                  \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("FAIL %s:%d: ", __func__, __LINE__);                                        \
            printf(__VA_ARGS__);                                                               \
            printf("\n");                                                                      \
            failures++;                                                                        \
        }                                                                                      \
    } while (0)

#define RC_BASE 0xb01ac0000ull
#define NHI_BASE 0xb01f00000ull
#define PDF_BASE 0xb01db0000ull

#define MAX_EVENTS 64

struct fake {
    char events[MAX_EVENTS][40];
    unsigned event_count;
    uint64_t now;

    /* The RC window only decodes once the block-init handshake has completed
     * -- this models the MEASURED hardware behaviour that produced
     * FAR 0xb01ac00a8 / ESR 0x96000010. */
    bool rc_decodes;
    uint32_t m3_control;
    uint32_t m3_state;
    /* How many readiness polls before the firmware reports ready. */
    unsigned ready_after;
    unsigned ready_polls;

    bool block_init_requested;
    /* Whether the handshake actually brings the RC window up. Setting this
     * false models a run where the block reports done but the power votes
     * were wrong, so the aperture stays undecoded. */
    bool block_init_opens_window;
    bool rtkit_ok;
    bool power_running_ok;
    bool nhi_ok;
};

static void record(struct fake *fake, const char *event)
{
    if (fake->event_count >= MAX_EVENTS)
        return;
    snprintf(fake->events[fake->event_count], sizeof(fake->events[0]), "%s", event);
    fake->event_count++;
}

static int event_index(const struct fake *fake, const char *event)
{
    for (unsigned i = 0; i < fake->event_count; i++)
        if (strcmp(fake->events[i], event) == 0)
            return (int)i;
    return -1;
}

static uint32_t fake_read32(void *context, uint64_t address, bool *ok)
{
    struct fake *fake = context;
    if (!fake->rc_decodes) {
        record(fake, "rc-abort");
        *ok = false;
        return 0;
    }
    *ok = true;
    if (address == RC_BASE + NTASI_ACIO_M3_CTRL) {
        record(fake, "read-m3-ctrl");
        return fake->m3_control;
    }
    if (address == RC_BASE + NTASI_ACIO_M3_STAT) {
        record(fake, "read-m3-stat");
        if (fake->ready_polls++ >= fake->ready_after)
            return NTASI_ACIO_M3_STAT_READY;
        return fake->m3_state;
    }
    return 0;
}

static bool fake_write32(void *context, uint64_t address, uint32_t value)
{
    struct fake *fake = context;
    if (!fake->rc_decodes) {
        record(fake, "rc-abort");
        return false;
    }
    if (address == RC_BASE + NTASI_ACIO_M3_CTRL) {
        record(fake, "write-m3-ctrl");
        fake->m3_control = value;
    }
    return true;
}

static void fake_delay(void *context, uint32_t usec)
{
    ((struct fake *)context)->now += usec;
}

static uint64_t fake_now(void *context)
{
    return ((struct fake *)context)->now;
}

static bool fake_set_power(void *context, uint32_t state, uint32_t mask)
{
    struct fake *fake = context;
    (void)mask;
    if (state == 5)
        record(fake, "power-initial");
    else if (state == 7) {
        record(fake, "power-running");
        if (!fake->power_running_ok)
            return false;
    } else
        record(fake, "power-off");
    return true;
}

static bool fake_set_phy(void *context, bool thunderbolt, bool flipped)
{
    (void)thunderbolt;
    (void)flipped;
    record(context, "phy-routed");
    return true;
}

static void fake_clear_phy(void *context)
{
    record(context, "phy-cleared");
}

static bool fake_block_init_request(void *context)
{
    struct fake *fake = context;
    record(fake, "block-init-request");
    fake->block_init_requested = true;
    /* The handshake is what makes the RC window decode -- unless the test is
     * modelling a complex that never really came up. */
    fake->rc_decodes = fake->block_init_opens_window;
    return true;
}

static bool fake_block_init_done(void *context, bool *done)
{
    struct fake *fake = context;
    *done = fake->block_init_requested;
    return true;
}

static bool fake_rtkit_boot(void *context, uint32_t timeout_us)
{
    struct fake *fake = context;
    (void)timeout_us;
    record(fake, "rtkit-boot");
    return fake->rtkit_ok;
}

static void fake_rtkit_shutdown(void *context)
{
    record(context, "rtkit-shutdown");
}

static bool fake_tunables(void *context, const struct ntasi_acio_resources *resources)
{
    (void)resources;
    record(context, "tunables");
    return true;
}

static bool fake_dma_start(void *context)
{
    record(context, "dma-start");
    return true;
}

static void fake_dma_stop(void *context)
{
    record(context, "dma-stop");
}

static bool fake_nhi_start(void *context, const struct ntasi_acio_resources *resources,
                           uint32_t cable_info)
{
    struct fake *fake = context;
    (void)resources;
    (void)cable_info;
    record(fake, "nhi-start");
    return fake->nhi_ok;
}

static void fake_nhi_stop(void *context)
{
    record(context, "nhi-stop");
}

static const struct ntasi_acio_ops FAKE_OPS = {
    .read32 = fake_read32,
    .write32 = fake_write32,
    .delay_us = fake_delay,
    .now_us = fake_now,
    .set_power_state = fake_set_power,
    .set_phy_routed = fake_set_phy,
    .clear_phy_routed = fake_clear_phy,
    .block_init_request = fake_block_init_request,
    .block_init_done = fake_block_init_done,
    .rtkit_boot = fake_rtkit_boot,
    .rtkit_shutdown = fake_rtkit_shutdown,
    .apply_tunables = fake_tunables,
    .dma_protection_start = fake_dma_start,
    .dma_protection_stop = fake_dma_stop,
    .nhi_start = fake_nhi_start,
    .nhi_stop = fake_nhi_stop,
};

static const struct ntasi_acio_resources RESOURCES = {
    .nhi_base = NHI_BASE,
    .nhi_size = 0x100000,
    .pdf_base = PDF_BASE,
    .pdf_size = 0x30004,
    .rc_base = RC_BASE,
    .rc_size = 0x4000,
    .power_gate_count = 4,
    .ring_count = 12,
    .index = 1,
};

static void fake_reset(struct fake *fake)
{
    memset(fake, 0, sizeof(*fake));
    fake->rtkit_ok = true;
    fake->power_running_ok = true;
    fake->nhi_ok = true;
    fake->block_init_opens_window = true;
    fake->m3_control = 0x00000001u; /* an unrelated bit that must survive */
}

static void test_the_happy_path_is_in_apples_order(void)
{
    struct fake fake;
    struct ntasi_acio_controller controller;
    fake_reset(&fake);

    CHECK(ntasi_acio_init(&controller, &RESOURCES, &FAKE_OPS, &fake) == NTASI_ACIO_OK,
          "init");
    CHECK(ntasi_acio_start(&controller, NTASI_ACIO_CABLE_PRESENT, false, false) ==
              NTASI_ACIO_OK,
          "start returned %s", ntasi_acio_error_name(controller.last_error));
    CHECK(controller.phase == NTASI_ACIO_PHASE_NHI_READY, "phase %s",
          ntasi_acio_phase_name(controller.phase));

    /* Ordering, not merely presence. Each of these was wrong in some earlier
     * implementation and none of them fails loudly on hardware. */
    static const char *const order[] = {
        "power-initial",       /* PWRGATE before the PHY moves            */
        "phy-routed",          /* PHY routed before ACTIVE                */
        "power-running",       /* ACTIVE before the block handshake       */
        "block-init-request",  /* handshake before ANY RC access          */
        "read-m3-ctrl",        /* read before write: it is an RMW         */
        "write-m3-ctrl",       /* release the core                        */
        "rtkit-boot",          /* mailbox negotiation                     */
        "read-m3-stat",        /* only now is the readiness poll legal    */
        "tunables",            /* after ready, per Linux apple.c:576      */
        "dma-start",
        "nhi-start",
    };
    int previous = -1;
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        const int at = event_index(&fake, order[i]);
        CHECK(at >= 0, "event %s never happened", order[i]);
        CHECK(at > previous, "event %s is out of order (index %d after %d)", order[i], at,
              previous);
        if (at > previous)
            previous = at;
    }

    /* The release must PRESERVE the bits it found. */
    CHECK(controller.m3_control_before == 0x00000001u, "before %#x",
          controller.m3_control_before);
    CHECK(controller.m3_control_after == (0x00000001u | NTASI_ACIO_M3_CTRL_START),
          "after %#x -- the release must OR, not assign", controller.m3_control_after);
}

static void test_no_rc_access_happens_before_the_block_handshake(void)
{
    /* This is the whole MEASURED bug: an RC read issued before the complex is
     * ready aborts and reboots the target. The fake refuses RC access until
     * the handshake, so any premature access shows up as "rc-abort". */
    struct fake fake;
    struct ntasi_acio_controller controller;
    fake_reset(&fake);

    CHECK(ntasi_acio_init(&controller, &RESOURCES, &FAKE_OPS, &fake) == NTASI_ACIO_OK,
          "init");
    CHECK(ntasi_acio_start(&controller, NTASI_ACIO_CABLE_PRESENT, false, false) ==
              NTASI_ACIO_OK,
          "start");
    CHECK(event_index(&fake, "rc-abort") < 0,
          "the sequence touched the RC window before it decoded");
}

static void test_a_null_callback_is_refused_at_init_not_dereferenced_later(void)
{
    struct fake fake;
    struct ntasi_acio_controller controller;
    fake_reset(&fake);

    /* Discovering a missing callback halfway through the sequence would crash
     * on a half-powered complex -- and a crash does not run the teardown that
     * a half-powered complex requires. Every entry is checked up front. */
    static const size_t offsets[] = {
        offsetof(struct ntasi_acio_ops, read32),
        offsetof(struct ntasi_acio_ops, write32),
        offsetof(struct ntasi_acio_ops, block_init_request),
        offsetof(struct ntasi_acio_ops, block_init_done),
        offsetof(struct ntasi_acio_ops, rtkit_boot),
        offsetof(struct ntasi_acio_ops, nhi_start),
        offsetof(struct ntasi_acio_ops, nhi_stop),
    };
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        struct ntasi_acio_ops ops = FAKE_OPS;
        memset((char *)&ops + offsets[i], 0, sizeof(void (*)(void)));
        CHECK(ntasi_acio_init(&controller, &RESOURCES, &ops, &fake) ==
                  NTASI_ACIO_ERR_ARGUMENT,
              "a NULL callback at offset %zu must be refused at init", offsets[i]);
    }

    /* Resources are checked too: an rc_base of 0 would make every RC access an
     * access to low memory. */
    struct ntasi_acio_resources broken = RESOURCES;
    broken.rc_base = 0;
    CHECK(ntasi_acio_init(&controller, &broken, &FAKE_OPS, &fake) == NTASI_ACIO_ERR_ARGUMENT,
          "a zero rc_base must be refused");
}

static void test_a_dead_rc_window_is_reported_as_m3_start(void)
{
    struct fake fake;
    struct ntasi_acio_controller controller;
    fake_reset(&fake);

    /* The block reports done but the aperture never comes up -- the shape of a
     * run whose power votes were wrong. MEASURED: on real hardware this used
     * to be a synchronous external abort that rebooted the machine. It must
     * now be an attributed error with the target still running. */
    fake.block_init_opens_window = false;

    CHECK(ntasi_acio_init(&controller, &RESOURCES, &FAKE_OPS, &fake) == NTASI_ACIO_OK,
          "init");
    CHECK(ntasi_acio_start(&controller, NTASI_ACIO_CABLE_PRESENT, false, false) ==
              (int)NTASI_ACIO_ERR_M3_START,
          "a dead RC window must be reported as m3-start, got %s",
          ntasi_acio_error_name(controller.last_error));
    CHECK(controller.phase == NTASI_ACIO_PHASE_FAILED, "phase %s",
          ntasi_acio_phase_name(controller.phase));
    CHECK(event_index(&fake, "rc-abort") >= 0, "the fault must have been observed");
    /* The release must never have been attempted against a dead window. */
    CHECK(event_index(&fake, "write-m3-ctrl") < 0,
          "no store may be issued after the read faulted");
    /* And RTKit must not have been started on a complex that cannot answer. */
    CHECK(event_index(&fake, "rtkit-boot") < 0,
          "RTKit must not be booted against a dead RC window");

    /* Teardown from this state must still undo the power and the PHY. */
    ntasi_acio_stop(&controller);
    CHECK(event_index(&fake, "phy-cleared") >= 0, "the PHY must be released");
    CHECK(event_index(&fake, "power-off") >= 0, "power must be dropped");
}

static void test_teardown_unwinds_in_reverse_and_only_what_was_done(void)
{
    struct fake fake;
    struct ntasi_acio_controller controller;

    /* Fail at RTKit boot: power and PHY are up, DMA and NHI never were. */
    fake_reset(&fake);
    fake.rtkit_ok = false;
    CHECK(ntasi_acio_init(&controller, &RESOURCES, &FAKE_OPS, &fake) == NTASI_ACIO_OK,
          "init");
    CHECK(ntasi_acio_start(&controller, NTASI_ACIO_CABLE_PRESENT, false, false) ==
              (int)NTASI_ACIO_ERR_M3_RTKIT,
          "rtkit failure must be reported as m3-rtkit-boot");

    ntasi_acio_stop(&controller);
    /* Nothing that never started may be stopped. */
    CHECK(event_index(&fake, "nhi-stop") < 0, "the NHI was never started");
    CHECK(event_index(&fake, "dma-stop") < 0, "DMA protection was never started");
    /* But the RTKit attempt WAS made, so it must be shut down even though it
     * failed -- a half-negotiated mailbox is exactly what needs cleaning up. */
    CHECK(event_index(&fake, "rtkit-shutdown") >= 0,
          "an attempted RTKit boot must still be shut down");
    CHECK(event_index(&fake, "phy-cleared") >= 0, "the PHY must be released");
    CHECK(event_index(&fake, "power-off") >= 0, "power must be dropped");
    CHECK(event_index(&fake, "rtkit-shutdown") < event_index(&fake, "power-off"),
          "the M3 must go down BEFORE its power does");
    CHECK(controller.phase == NTASI_ACIO_PHASE_OFF, "stop lands in OFF");

    /* Full teardown from a healthy complex: strict reverse order. */
    fake_reset(&fake);
    CHECK(ntasi_acio_init(&controller, &RESOURCES, &FAKE_OPS, &fake) == NTASI_ACIO_OK,
          "init");
    CHECK(ntasi_acio_start(&controller, NTASI_ACIO_CABLE_PRESENT, false, false) ==
              NTASI_ACIO_OK,
          "start");
    ntasi_acio_stop(&controller);
    const int nhi = event_index(&fake, "nhi-stop");
    const int dma = event_index(&fake, "dma-stop");
    const int rtkit = event_index(&fake, "rtkit-shutdown");
    const int power = event_index(&fake, "power-off");
    CHECK(nhi >= 0 && dma > nhi && rtkit > dma && power > rtkit,
          "teardown order must be NHI, DMA, RTKit, power (got %d %d %d %d)", nhi, dma, rtkit,
          power);
}

static void test_a_missing_cable_is_refused(void)
{
    struct fake fake;
    struct ntasi_acio_controller controller;
    fake_reset(&fake);

    CHECK(ntasi_acio_init(&controller, &RESOURCES, &FAKE_OPS, &fake) == NTASI_ACIO_OK,
          "init");
    CHECK(ntasi_acio_start(&controller, 0, false, false) == (int)NTASI_ACIO_ERR_CABLE,
          "cable_info 0 must be refused");
    /* And nothing may have been powered on in the process. */
    CHECK(event_index(&fake, "power-initial") < 0,
          "a refused start must not have touched power");
}

static void test_the_power_domain_remap_is_apples(void)
{
    uint32_t index = 0;

    /* Four gates: the remap is ACTIVE. logical {0,1,2,4} -> ADT {1,2,3,0}. */
    static const uint32_t logical[] = {0, 1, 2, 4};
    static const uint32_t expected[] = {1, 2, 3, 0};
    bool seen[4] = {false, false, false, false};
    for (size_t i = 0; i < 4; i++) {
        CHECK(ntasi_acio_power_domain_index(4, logical[i], &index) == NTASI_ACIO_OK,
              "logical %u on a 4-gate part", logical[i]);
        CHECK(index == expected[i], "logical %u -> ADT %u, expected %u", logical[i], index,
              expected[i]);
        CHECK(index < 4 && !seen[index], "ADT index %u claimed twice", index);
        seen[index] = true;
    }
    /* All four logical domains must land on four DISTINCT entries -- a remap
     * that collides silently drops a vote. */
    for (size_t i = 0; i < 4; i++)
        CHECK(seen[i], "ADT entry %zu is claimed by no logical domain", i);

    /* Three gates: the remap is INACTIVE. Covering only the >3 branch would
     * leave this one free to invert unnoticed. */
    for (uint32_t l = 0; l < 3; l++) {
        CHECK(ntasi_acio_power_domain_index(3, l, &index) == NTASI_ACIO_OK,
              "logical %u on a 3-gate part", l);
        CHECK(index == l, "the 3-gate layout must not remap: %u -> %u", l, index);
    }
    CHECK(ntasi_acio_power_domain_index(3, 4, &index) == NTASI_ACIO_ERR_ARGUMENT,
          "logical 4 does not exist on a 3-gate part");

    CHECK(ntasi_acio_power_domain_index(4, 3, &index) == NTASI_ACIO_ERR_ARGUMENT,
          "logical 3 is not a name Apple uses");
    CHECK(ntasi_acio_power_domain_index(4, 5, &index) == NTASI_ACIO_ERR_ARGUMENT,
          "logical 5 does not exist");
    CHECK(ntasi_acio_power_domain_index(0, 0, &index) == NTASI_ACIO_ERR_ARGUMENT,
          "a part with no gates must be refused");
}

static void test_cable_info_encoding(void)
{
    uint32_t info = 0;

    CHECK(ntasi_acio_cable_info(false, false, false, false, false, false, &info) ==
              NTASI_ACIO_OK,
          "usb4 cable");
    /* A native USB4 link is always reported as an active cable and never
     * carries the Thunderbolt-legacy descriptors. */
    CHECK(info == (NTASI_ACIO_CABLE_PRESENT | NTASI_ACIO_CABLE_ACTIVE), "usb4 info %#x",
          info);
    CHECK((info & NTASI_ACIO_CABLE_TBT2_3) == 0, "usb4 must not claim TBT2/3");

    CHECK(ntasi_acio_cable_info(true, true, true, true, true, true, &info) == NTASI_ACIO_OK,
          "tbt cable");
    CHECK((info & NTASI_ACIO_CABLE_PRESENT) != 0, "present");
    CHECK((info & NTASI_ACIO_CABLE_TBT2_3) != 0, "tbt");
    CHECK((info & NTASI_ACIO_CABLE_ACTIVE) != 0, "active");
    CHECK((info & NTASI_ACIO_CABLE_LINK_TRAINING) != 0, "link training");
    CHECK((info & NTASI_ACIO_CABLE_20_GBPS) != 0, "20 gbps");
    CHECK((info & NTASI_ACIO_CABLE_LEGACY_ADAPTER) != 0, "legacy adapter");
    CHECK((info & NTASI_ACIO_CABLE_ORIENTATION_REVERSE) != 0, "flipped");

    /* Orientation is independent of transport. */
    CHECK(ntasi_acio_cable_info(false, false, false, false, false, true, &info) ==
              NTASI_ACIO_OK &&
              (info & NTASI_ACIO_CABLE_ORIENTATION_REVERSE) != 0,
          "a flipped USB4 cable must still report reverse orientation");

    /* Cable info is never zero once a cable is described -- zero is the value
     * that means "no cable", and start() refuses it. */
    CHECK(info != 0, "a described cable must never encode as 0");
}

static void test_firmware_ready_predicate(void)
{
    CHECK(ntasi_acio_firmware_ready(0x01000000u), "the ready encoding");
    CHECK(ntasi_acio_firmware_ready(0x0100abcdu), "low bits are not part of the field");
    CHECK(!ntasi_acio_firmware_ready(0), "zero is not ready");
    CHECK(!ntasi_acio_firmware_ready(0x02000000u), "a different state is not ready");
    /* An all-ones read is what a bus error USED to look like before the
     * fault-reporting path existed. It must not be mistaken for readiness. */
    CHECK(!ntasi_acio_firmware_ready(0xffffffffu), "all-ones is not ready");
}

static void test_m3_release_never_clears_unknown_bits(void)
{
    uint32_t next = 0;
    CHECK(ntasi_acio_m3_release_value(0xdeadbee0u, &next) == NTASI_ACIO_OK, "release value");
    CHECK(next == (0xdeadbee0u | NTASI_ACIO_M3_CTRL_START), "got %#x", next);
    CHECK((next & 0xdeadbee0u) == 0xdeadbee0u, "every original bit must survive");
    CHECK(ntasi_acio_m3_release_value(0, NULL) == NTASI_ACIO_ERR_ARGUMENT, "NULL refused");
}

int main(void)
{
    test_the_happy_path_is_in_apples_order();
    test_no_rc_access_happens_before_the_block_handshake();
    test_a_null_callback_is_refused_at_init_not_dereferenced_later();
    test_a_dead_rc_window_is_reported_as_m3_start();
    test_teardown_unwinds_in_reverse_and_only_what_was_done();
    test_a_missing_cable_is_refused();
    test_the_power_domain_remap_is_apples();
    test_cable_info_encoding();
    test_firmware_ready_predicate();
    test_m3_release_never_clears_unknown_bits();

    if (failures) {
        printf("Apple USB4 ACIO core tests: %u FAILURE(S)\n", failures);
        return EXIT_FAILURE;
    }
    printf("Apple USB4 ACIO core tests: PASS\n");
    return EXIT_SUCCESS;
}
