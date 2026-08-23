/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_cmdstream.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("agx-cmdstream: FAIL: %s\n", what);
        exit(1);
    }
}

/* --------------------------------------------------------------------
 * RTKit GPU messages (agx/__init__.py:12-32; gpu.rs:91-113,1120-1125)
 * -------------------------------------------------------------------- */

static void test_messages(void)
{
    check(ntasi_agx_msg_init(0xffffffa000000000ull) == 0x00810fa000000000ull, "msg_init");

    check(ntasi_agx_msg_doorbell(ntasi_agx_doorbell_pipe(NTASI_AGX_PIPE_COMPUTE, 0)) ==
              0x0083000000000002ull,
          "doorbell compute p0");
    check(ntasi_agx_msg_doorbell(ntasi_agx_doorbell_pipe(NTASI_AGX_PIPE_FRAGMENT, 3)) ==
              0x008300000000000dull,
          "doorbell fragment p3");
    check(ntasi_agx_msg_doorbell(ntasi_agx_doorbell_pipe(NTASI_AGX_PIPE_VERTEX, 0)) ==
              0x0083000000000000ull,
          "doorbell vertex p0");
    check(ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW) == 0x0083000000000010ull,
          "doorbell kickfw");
    check(ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL) == 0x0083000000000011ull,
          "doorbell devctrl");

    check(ntasi_agx_msg_fwctl() == 0x0084000000000000ull, "msg_fwctl");

    check(ntasi_agx_msg_is_rx_doorbell(0x0042000000000000ull) == true, "rx doorbell exact");
    check(ntasi_agx_msg_is_rx_doorbell(0x0042000000000001ull) == false, "rx doorbell low bit set");
    check(ntasi_agx_msg_is_rx_doorbell(0x0043000000000000ull) == false, "rx doorbell wrong type");
}

/* --------------------------------------------------------------------
 * Channel ring index math (channels.py:487-497; channel.rs:74-90,148-173)
 * -------------------------------------------------------------------- */

static void test_ring_math(void)
{
    struct ntasi_agx_ring pipe_ring = {0x100u, 0x30u};
    struct ntasi_agx_ring event_ring = {0x100u, 0x38u};

    check(ntasi_agx_ring_next(&pipe_ring, 0xffu) == 0u, "ring_next wraps at count");
    check(ntasi_agx_ring_next(&pipe_ring, 0x41u) == 0x42u, "ring_next simple step");

    check(ntasi_agx_ring_full(&pipe_ring, 0x42u, 0x43u) == true, "ring_full true");
    check(ntasi_agx_ring_full(&pipe_ring, 0x42u, 0x44u) == false, "ring_full false");
    check(ntasi_agx_ring_full(&pipe_ring, 0xffu, 0u) == true, "ring_full wrap-around");

    check(ntasi_agx_ring_empty(5u, 5u) == true, "ring_empty true");
    check(ntasi_agx_ring_empty(5u, 6u) == false, "ring_empty false");

    /* Event channel, entry 0x21: 0x38 * 0x21 == 0x738. */
    check(ntasi_agx_ring_msg_off(&event_ring, 0x21u) == 0x738ull, "ring_msg_off event ch");
    check(ntasi_agx_ring_msg_off(&pipe_ring, 0u) == 0ull, "ring_msg_off idx0");

    check(NTASI_AGX_CHANSTATE_RPTR == 0x00u, "chanstate rptr off");
    check(NTASI_AGX_CHANSTATE_WPTR == 0x20u, "chanstate wptr off");
    check(NTASI_AGX_CHANSTATE_SIZE == 0x30u, "chanstate size");
    check(NTASI_AGX_FWCTLSTATE_RPTR == 0x00u, "fwctlstate rptr off");
    check(NTASI_AGX_FWCTLSTATE_WPTR == 0x10u, "fwctlstate wptr off");

    check(ntasi_agx_chanstate_off(3u) == 0x90ull, "chanstate_off(3)");
    check(ntasi_agx_chanstate_off(0u) == 0ull, "chanstate_off(0)");
}

/* --------------------------------------------------------------------
 * 17-channel catalog (channels.py:454-485,11-14,160-163,319-322)
 * -------------------------------------------------------------------- */

static void expect_geom(const struct ntasi_agx_ver *v, unsigned chan, uint32_t msg_size,
                         uint32_t count, unsigned subrings, const char *what)
{
    struct ntasi_agx_ring r;
    unsigned sub = 0xffu;
    int rc = ntasi_agx_channel_geom(v, chan, &r, &sub);
    check(rc == NTASI_AGX_OK, what);
    if (r.msg_size != msg_size || r.count != count || sub != subrings) {
        printf("agx-cmdstream: FAIL: %s (got msg_size=%#x count=%#x subrings=%u)\n", what,
               r.msg_size, r.count, sub);
        exit(1);
    }
}

static void test_channel_geom(void)
{
    /* Pipe channels (0-11): narrow by default, wide only for G14-non-X
     * firmware >= 13.2 (channels.py:11-14). */
    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_TA0, 0x30u, 0x100u, 1u, "g13 TA0 narrow");
    expect_geom(&ntasi_agx_ver_g14_pre13_2, NTASI_AGX_CHAN_3D0, 0x30u, 0x100u, 1u,
                "g14 pre-13.2 3D0 narrow");
    expect_geom(&ntasi_agx_ver_g14_13_2, NTASI_AGX_CHAN_CL3, 0x40u, 0x100u, 1u,
                "g14 13.2 CL3 wide");
    /* G14X itself falls outside "G < G14X", so it stays narrow even though
     * its firmware is 13.5 >= 13.2 (channels.py:11-14). */
    expect_geom(&ntasi_agx_ver_g14x, NTASI_AGX_CHAN_TA1, 0x30u, 0x100u, 1u,
                "g14x TA1 narrow (excluded by G < G14X)");

    /* DevCtrl (12) shares the same wide predicate (channels.py:160-163). */
    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_DEVCTRL, 0x30u, 0x100u, 1u, "g13 devctrl narrow");
    expect_geom(&ntasi_agx_ver_g14_13_2, NTASI_AGX_CHAN_DEVCTRL, 0x40u, 0x100u, 1u,
                "g14 13.2 devctrl wide");

    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_EVENT, 0x38u, 0x100u, 1u, "event chan");
    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_FWLOG, 0x38u, 0x100u, 6u,
                "fwlog index channel (6 subrings; payload separate)");
    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_KTRACE, 0x38u, 0x200u, 1u, "ktrace chan");

    /* Stats: V < V13_0B4 -> 0x30, else 0x40 (channels.py:319-322). */
    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_STATS, 0x30u, 0x100u, 1u, "stats fw12.3 narrow");
    expect_geom(&ntasi_agx_ver_g14_13_2, NTASI_AGX_CHAN_STATS, 0x40u, 0x100u, 1u, "stats fw13.2 wide");

    expect_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_FWCTL, 0x14u, 0x100u, 1u, "fwctl chan");

    struct ntasi_agx_ring r;
    check(ntasi_agx_channel_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_FWCTL + 1, &r, NULL) ==
              NTASI_AGX_ERR_UNKNOWN_CHANNEL,
          "channel_geom rejects out-of-range index");
    check(ntasi_agx_channel_geom(NULL, NTASI_AGX_CHAN_TA0, &r, NULL) == NTASI_AGX_ERR_ARGUMENT,
          "channel_geom null ver");
    check(ntasi_agx_channel_geom(&ntasi_agx_ver_g13, NTASI_AGX_CHAN_TA0, NULL, NULL) ==
              NTASI_AGX_ERR_ARGUMENT,
          "channel_geom null out");
}

/* --------------------------------------------------------------------
 * Stamps / fences (event.rs:56-90,160-164) -- includes wrap-safety.
 * -------------------------------------------------------------------- */

static void test_stamps(void)
{
    check(ntasi_agx_stamp_init(5) == 0x05000000u, "stamp_init(5)");
    check(ntasi_agx_stamp_init(0) == 0u, "stamp_init(0)");
    check(ntasi_agx_stamp_init(0x7f) == 0x7f000000u, "stamp_init(127) max slot");

    check(ntasi_agx_stamp_next(0x050000ffu) == 0x050001ffu, "stamp_next simple");
    /* u32 wrap of the counter itself: 0xffffffff + 0x100 wraps to 0xff. */
    check(ntasi_agx_stamp_next(0xffffffffu) == 0x000000ffu, "stamp_next wraps u32");

    /* Wrap-safe delta: a=0x80, b=0xffffff80 -- b is "before" a across the
     * u32 wrap, so delta(a,b) is positive. */
    check(ntasi_agx_stamp_delta(0x00000080u, 0xffffff80u) == 1, "stamp_delta wrap-safe");
    check(ntasi_agx_stamp_delta(0xffffff80u, 0x00000080u) == -1, "stamp_delta wrap-safe reverse");
    check(ntasi_agx_stamp_delta(0x05000300u, 0x05000300u) == 0, "stamp_delta equal");
    check(ntasi_agx_stamp_delta(ntasi_agx_stamp_next(0x05000300u), 0x05000300u) == 1,
          "stamp_delta one step");

    check(ntasi_agx_stamp_reached(0x05000300u, 0x05000300u) == true, "stamp_reached equal");
    check(ntasi_agx_stamp_reached(0x05000400u, 0x05000300u) == true, "stamp_reached ahead");
    check(ntasi_agx_stamp_reached(0x05000200u, 0x05000300u) == false, "stamp_reached behind");
    /* Reached across the u32 wrap. */
    check(ntasi_agx_stamp_reached(0x00000080u, 0xffffff80u) == true, "stamp_reached wrap");
}

/* --------------------------------------------------------------------
 * Barrier golden bytes -- cmdqueue.py:9-27, captured example at :14-16.
 * -------------------------------------------------------------------- */

static void test_barrier_golden(void)
{
    static const uint8_t golden[0x20] = {
        0x04, 0x00, 0x00, 0x00, 0x18, 0x80, 0x37, 0x0c, 0xa0, 0xff, 0xff, 0xff,
        0x00, 0x0c, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00,
        0x9a, 0x2c, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00,
    };
    uint8_t buf[0x40];
    size_t len;
    int rc;

    /* G13/G14: unpadded, exactly the captured 0x20-byte example. The struct
     * ends at 0x20 here, so internal_barrier_type has nowhere to go and a
     * non-zero request must not perturb the golden bytes. */
    len = sizeof(buf);
    rc = ntasi_agx_pack_barrier(&ntasi_agx_ver_g13, 0xffffffa00c378018ull, 0xc00u, 6u, 0x900u,
                                 0x08002c9au, 1u, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_barrier g13 ok");
    check(len == 0x20u, "pack_barrier g13 len");
    if (memcmp(buf, golden, sizeof(golden)) != 0) {
        printf("agx-cmdstream: FAIL: pack_barrier g13 golden bytes mismatch\n");
        exit(1);
    }

    /* G14X internal render barrier: internal_barrier_type = 0, so the whole
     * +0x20..+0x40 tail stays zero -- the historical shape. */
    len = sizeof(buf);
    rc = ntasi_agx_pack_barrier(&ntasi_agx_ver_g14x, 0xffffffa00c378018ull, 0xc00u, 6u, 0x900u,
                                 0x08002c9au, 0u, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_barrier g14x ok");
    check(len == 0x40u, "pack_barrier g14x len");
    if (memcmp(buf, golden, sizeof(golden)) != 0) {
        printf("agx-cmdstream: FAIL: pack_barrier g14x head bytes mismatch\n");
        exit(1);
    }
    static const uint8_t zero_pad[0x20] = {0};
    if (memcmp(buf + 0x20, zero_pad, sizeof(zero_pad)) != 0) {
        printf("agx-cmdstream: FAIL: pack_barrier g14x pad not zero\n");
        exit(1);
    }

    /* G14X explicit barrier: internal_barrier_type = 1 lands at +0x20 and
     * NOTHING else moves. Asahi writes 1 here for the explicit cross-command
     * barrier and 0 for the internal render one (queue/mod.rs:814 vs
     * queue/render.rs:366); leaving it always-zero made every explicit barrier
     * claim to be an internal one. */
    len = sizeof(buf);
    rc = ntasi_agx_pack_barrier(&ntasi_agx_ver_g14x, 0xffffffa00c378018ull, 0xc00u, 6u, 0x900u,
                                 0x08002c9au, 1u, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_barrier g14x explicit ok");
    check(len == 0x40u, "pack_barrier g14x explicit len");
    if (memcmp(buf, golden, sizeof(golden)) != 0) {
        printf("agx-cmdstream: FAIL: pack_barrier g14x explicit head mismatch\n");
        exit(1);
    }
    check(buf[0x20] == 1u && buf[0x21] == 0u && buf[0x22] == 0u && buf[0x23] == 0u,
          "pack_barrier g14x internal_barrier_type at +0x20");
    if (memcmp(buf + 0x24, zero_pad, 0x1cu) != 0) {
        printf("agx-cmdstream: FAIL: pack_barrier g14x tail after type not zero\n");
        exit(1);
    }

    /* Buffer-too-small reports the required size without writing. */
    uint8_t small[4] = {0xaa, 0xaa, 0xaa, 0xaa};
    len = sizeof(small);
    rc = ntasi_agx_pack_barrier(&ntasi_agx_ver_g13, 0, 0, 0, 0, 0, 0, small, &len);
    check(rc == NTASI_AGX_ERR_RANGE, "pack_barrier reports range error");
    check(len == 0x20u, "pack_barrier reports required size");
    check(small[0] == 0xaa, "pack_barrier does not write on range error");

    /* Argument guards. */
    check(ntasi_agx_pack_barrier(NULL, 0, 0, 0, 0, 0, 0, buf, &len) == NTASI_AGX_ERR_ARGUMENT,
          "pack_barrier null ver");
    len = sizeof(buf);
    check(ntasi_agx_pack_barrier(&ntasi_agx_ver_g13, 0, 0, 0, 0, 0, 0, NULL, &len) ==
              NTASI_AGX_ERR_ARGUMENT,
          "pack_barrier null buf");
}

/* --------------------------------------------------------------------
 * RunCmdQueueMsg (channels.py:11-27; fw/channels.rs:125-141)
 * -------------------------------------------------------------------- */

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get_u64le(const uint8_t *p)
{
    return (uint64_t)get_u32le(p) | ((uint64_t)get_u32le(p + 4) << 32);
}

static void test_run_cmdqueue(void)
{
    uint8_t buf[0x40];
    size_t len;
    int rc;

    len = sizeof(buf);
    rc = ntasi_agx_pack_run_cmdqueue(&ntasi_agx_ver_g13, 1u /* Submit3D */,
                                      0xffffffa000123450ull, 0x77u, 6u, true, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_run_cmdqueue g13 ok");
    check(len == 0x30u, "pack_run_cmdqueue g13 len narrow");
    check(get_u32le(buf + 0x00) == 1u, "run_cmdqueue queue_type");
    check(get_u64le(buf + 0x04) == 0xffffffa000123450ull, "run_cmdqueue cmdqueue_dva");
    check(get_u32le(buf + 0x0c) == 0x77u, "run_cmdqueue head");
    check(get_u32le(buf + 0x10) == 6u, "run_cmdqueue event_number");
    check(get_u32le(buf + 0x14) == 1u, "run_cmdqueue new_queue true -> 1");

    len = sizeof(buf);
    rc = ntasi_agx_pack_run_cmdqueue(&ntasi_agx_ver_g13, 0u, 0, 0, 0, false, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_run_cmdqueue new_queue false ok");
    check(get_u32le(buf + 0x14) == 0u, "run_cmdqueue new_queue false -> 0");

    /* Wide (0x40) only for G14-non-X, firmware >= 13.2. */
    len = sizeof(buf);
    rc = ntasi_agx_pack_run_cmdqueue(&ntasi_agx_ver_g14_13_2, 2u, 0, 0, 0, false, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_run_cmdqueue g14 13.2 ok");
    check(len == 0x40u, "pack_run_cmdqueue g14 13.2 len wide");

    len = sizeof(buf);
    rc = ntasi_agx_pack_run_cmdqueue(&ntasi_agx_ver_g14_pre13_2, 2u, 0, 0, 0, false, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_run_cmdqueue g14 pre-13.2 ok");
    check(len == 0x30u, "pack_run_cmdqueue g14 pre-13.2 stays narrow");

    len = sizeof(buf);
    rc = ntasi_agx_pack_run_cmdqueue(&ntasi_agx_ver_g14x, 2u, 0, 0, 0, false, buf, &len);
    check(rc == NTASI_AGX_OK, "pack_run_cmdqueue g14x ok");
    check(len == 0x30u, "pack_run_cmdqueue g14x stays narrow (excluded by G < G14X)");

    /* Range error reports the required size. */
    uint8_t small[8];
    len = sizeof(small);
    rc = ntasi_agx_pack_run_cmdqueue(&ntasi_agx_ver_g13, 0, 0, 0, 0, false, small, &len);
    check(rc == NTASI_AGX_ERR_RANGE, "pack_run_cmdqueue range error");
    check(len == 0x30u, "pack_run_cmdqueue reports required size");
}

static void test_device_control_initialize(void)
{
    uint8_t buffer[0x40];
    size_t length = sizeof(buffer);

    memset(buffer, 0xaa, sizeof(buffer));
    check(ntasi_agx_pack_device_control_initialize(
              &ntasi_agx_ver_g14x, buffer, &length) == NTASI_AGX_OK,
          "pack DeviceControl Initialize for G14X");
    /*
     * G14X/13.5 is >= 13.3, so Initialize is 0x1a. This assertion is the
     * regression guard for the firmware-boot bug where 0x19 (Write32 on this
     * firmware) was sent instead. Anchors: linux-asahi fw/channels.rs:176-177
     * plus m1n1 fw/agx/channels.py:87-90.
     */
    check(length == 0x30 && get_u32le(buffer) == 0x1a,
          "DeviceControl Initialize has exact G14X size and 13.3+ discriminant");
    for (size_t i = 4; i < length; i++)
        check(buffer[i] == 0, "DeviceControl Initialize payload is zero");

    length = sizeof(buffer);
    check(ntasi_agx_pack_device_control_initialize(
              &ntasi_agx_ver_g14_13_2, buffer, &length) == NTASI_AGX_OK &&
              length == 0x40,
          "plain G14 13.2 DeviceControl Initialize is wide");
    /* 13.2 and 13.0 are both < 13.3 and keep the unshifted 0x19. */
    check(get_u32le(buffer) == 0x19,
          "pre-13.3 DeviceControl Initialize keeps the unshifted discriminant");

    /* Pin the version boundary directly on both opcode accessors. */
    check(ntasi_agx_devctrl_opcode_initialize(&ntasi_agx_ver_g13) == 0x19 &&
              ntasi_agx_devctrl_opcode_initialize(
                  &ntasi_agx_ver_g14_pre13_2) == 0x19 &&
              ntasi_agx_devctrl_opcode_initialize(
                  &ntasi_agx_ver_g14_13_2) == 0x19 &&
              ntasi_agx_devctrl_opcode_initialize(&ntasi_agx_ver_g14x) == 0x1a,
          "Initialize opcode shifts 0x19 -> 0x1a exactly at firmware 13.3");
    check(ntasi_agx_devctrl_opcode_recover_channel(&ntasi_agx_ver_g13) == 0x0e &&
              ntasi_agx_devctrl_opcode_recover_channel(
                  &ntasi_agx_ver_g14_13_2) == 0x0e &&
              ntasi_agx_devctrl_opcode_recover_channel(
                  &ntasi_agx_ver_g14x) == 0x0f,
          "RecoverChannel opcode shifts 0x0e -> 0x0f exactly at firmware 13.3");
    length = 4;
    buffer[0] = 0xaa;
    check(ntasi_agx_pack_device_control_initialize(
              &ntasi_agx_ver_g14x, buffer, &length) == NTASI_AGX_ERR_RANGE &&
              length == 0x30 && buffer[0] == 0xaa,
          "DeviceControl Initialize reports required capacity without writing");
    check(ntasi_agx_pack_device_control_initialize(NULL, buffer, &length) ==
              NTASI_AGX_ERR_ARGUMENT,
          "DeviceControl Initialize rejects null version");
}

static void test_device_control_recover_channel(void)
{
    uint8_t buffer[0x40];
    size_t length = sizeof(buffer);

    memset(buffer, 0xaa, sizeof(buffer));
    check(ntasi_agx_pack_device_control_recover_channel(
              &ntasi_agx_ver_g14x, NTASI_AGX_PIPE_FRAGMENT,
              UINT64_C(0xffffffae12340000), 0x1234u, buffer, &length) ==
              NTASI_AGX_OK,
          "pack DeviceControl RecoverChannel for G14X");
    check(length == 0x30, "RecoverChannel uses the narrow G14X size");
    check(get_u32le(buffer) == 0x0f,
          "RecoverChannel discriminant is 0x0f on firmware 13.5");
    check(get_u32le(buffer + 4) == NTASI_AGX_PIPE_FRAGMENT,
          "RecoverChannel pipe_type is at offset 0x04");
    check(get_u32le(buffer + 8) == 0x12340000u &&
              get_u32le(buffer + 0x0c) == 0xffffffaeu,
          "RecoverChannel work_queue is a little-endian u64 at offset 0x08");
    check(get_u32le(buffer + 0x10) == 0x1234u,
          "RecoverChannel event_value is at offset 0x10");
    for (size_t i = 0x14; i < length; i++)
        check(buffer[i] == 0, "RecoverChannel tail is zero padded");

    /* A GpuWeakPointer is NonZeroU64: a null work queue must never be sent. */
    length = sizeof(buffer);
    check(ntasi_agx_pack_device_control_recover_channel(
              &ntasi_agx_ver_g14x, NTASI_AGX_PIPE_COMPUTE, 0, 0, buffer,
              &length) == NTASI_AGX_ERR_ARGUMENT,
          "RecoverChannel rejects a null work-queue pointer");
    check(ntasi_agx_pack_device_control_recover_channel(
              &ntasi_agx_ver_g14x, NTASI_AGX_PIPE_COMPUTE + 1u,
              UINT64_C(0x1000), 0, buffer, &length) == NTASI_AGX_ERR_ARGUMENT,
          "RecoverChannel rejects an out-of-range pipe type");
    check(ntasi_agx_pack_device_control_recover_channel(
              NULL, 0, UINT64_C(0x1000), 0, buffer, &length) ==
              NTASI_AGX_ERR_ARGUMENT,
          "RecoverChannel rejects a null version");

    length = 4;
    buffer[0] = 0xaa;
    check(ntasi_agx_pack_device_control_recover_channel(
              &ntasi_agx_ver_g14x, NTASI_AGX_PIPE_VERTEX, UINT64_C(0x1000), 0,
              buffer, &length) == NTASI_AGX_ERR_RANGE &&
              length == 0x30 && buffer[0] == 0xaa,
          "RecoverChannel reports required capacity without writing");
}

static void test_device_control_destroy_context(void)
{
    struct ntasi_agx_destroy_context context = {
        .gpu_context_dva = UINT64_C(0xffffffa012345000),
        .ctx_0 = 0x31,
        .ctx_1 = 0x42,
        .ctx_4 = 0x53,
        .ctx_23 = 0x64,
    };
    struct ntasi_agx_devctrl_destroy_transaction transaction;
    struct ntasi_agx_devctrl_live live;
    uint8_t ring[4u * 0x30u];
    uint8_t state[NTASI_AGX_CHANSTATE_SIZE];
    uint8_t buffer[0x40];
    bool acknowledged;
    size_t length;

    memset(buffer, 0xaa, sizeof(buffer));
    length = sizeof(buffer);
    check(ntasi_agx_pack_device_control_destroy_context(
              &ntasi_agx_ver_g14x, &context, buffer, &length) ==
              NTASI_AGX_OK,
          "pack DeviceControl DestroyContext for G14X");
    check(length == 0x30u && get_u32le(buffer) == 0x18u,
          "DestroyContext is narrow and opcode 0x18 on firmware 13.5");
    check(buffer[0x08] == context.ctx_23 &&
              buffer[0x11] == context.ctx_0 &&
              buffer[0x12] == context.ctx_1 &&
              buffer[0x13] == context.ctx_4,
          "DestroyContext live context bytes use compact ABI offsets");
    check(get_u64le(buffer + 0x14) == context.gpu_context_dva,
          "DestroyContext GpuWeakPointer is packed at offset 0x14");
    check(get_u32le(buffer + 0x09) == 0u &&
              get_u32le(buffer + 0x0d) == 0u,
          "DestroyContext compact unknown u32 fields stay zero");
    for (size_t i = 0x1cu; i < length; i++)
        check(buffer[i] == 0u, "DestroyContext tail stays zero");
    check(ntasi_agx_devctrl_opcode_destroy_context(&ntasi_agx_ver_g13) ==
              0x17u &&
              ntasi_agx_devctrl_opcode_destroy_context(&ntasi_agx_ver_g14x) ==
              0x18u,
          "DestroyContext opcode shifts 0x17 -> 0x18 at firmware 13.3");

    length = 4u;
    buffer[0] = 0xaa;
    check(ntasi_agx_pack_device_control_destroy_context(
              &ntasi_agx_ver_g14x, &context, buffer, &length) ==
              NTASI_AGX_ERR_RANGE &&
              length == 0x30u && buffer[0] == 0xaa,
          "DestroyContext reports capacity without writing");
    context.gpu_context_dva = 0;
    length = sizeof(buffer);
    check(ntasi_agx_pack_device_control_destroy_context(
              &ntasi_agx_ver_g14x, &context, buffer, &length) ==
              NTASI_AGX_ERR_ARGUMENT,
          "DestroyContext rejects null GpuWeakPointer");
    context.gpu_context_dva = UINT64_C(0xffffffa012345000);

    ntasi_agx_destroy_context_cache_flush_init(&context);
    check(ntasi_agx_destroy_context_is_cache_flush(&context),
          "cache-flush DestroyContext has the exact sentinel identity");
    memset(buffer, 0xaa, sizeof(buffer));
    length = sizeof(buffer);
    check(ntasi_agx_pack_device_control_destroy_context(
              &ntasi_agx_ver_g14x, &context, buffer, &length) ==
              NTASI_AGX_OK &&
              length == 0x30u && get_u32le(buffer) == 0x18u &&
              buffer[0x08] == 0 && buffer[0x11] == 0xffu &&
              buffer[0x12] == 0xffu && buffer[0x13] == 0 &&
              get_u64le(buffer + 0x14) == 0,
          "cache-flush DestroyContext packs the source-pinned sentinel");
    context.ctx_4 = 1;
    length = sizeof(buffer);
    check(ntasi_agx_pack_device_control_destroy_context(
              &ntasi_agx_ver_g14x, &context, buffer, &length) ==
              NTASI_AGX_ERR_ARGUMENT,
          "null context pointer is accepted only for the exact cache flush");
    context.gpu_context_dva = UINT64_C(0xffffffa012345000);
    context.ctx_0 = 0x31;
    context.ctx_1 = 0x42;
    context.ctx_4 = 0x53;
    context.ctx_23 = 0x64;

    memset(ring, 0xa5, sizeof(ring));
    memset(state, 0, sizeof(state));
    live.ring = ring;
    live.ring_size = sizeof(ring);
    live.state = state;
    live.state_size = sizeof(state);
    live.message_count = 4u;
    live.message_size = 0x30u;
    ntasi_agx_devctrl_destroy_transaction_init(&transaction);
    check(ntasi_agx_devctrl_destroy_prepare(
              &ntasi_agx_ver_g14x, &context, &live, &transaction) ==
              NTASI_AGX_OK &&
              transaction.state == NTASI_AGX_DEVCTRL_DESTROY_PREPARED &&
              get_u32le(state + NTASI_AGX_CHANSTATE_WPTR) == 0u &&
              ring[0] == 0xa5,
          "DestroyContext prepare is reversible and writes no live byte");
    check(ntasi_agx_devctrl_destroy_write(&live, &transaction) ==
              NTASI_AGX_OK &&
              transaction.state == NTASI_AGX_DEVCTRL_DESTROY_WRITTEN &&
              get_u32le(ring) == 0x18u &&
              get_u32le(state + NTASI_AGX_CHANSTATE_WPTR) == 0u,
          "DestroyContext writes ring entry before publishing wptr");
    check(ntasi_agx_devctrl_destroy_publish(&live, &transaction) ==
              NTASI_AGX_OK &&
              transaction.state == NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED &&
              get_u32le(state + NTASI_AGX_CHANSTATE_WPTR) == 1u,
          "DestroyContext publication advances wptr exactly once");
    check(ntasi_agx_devctrl_destroy_observe(
              &live, &transaction, &acknowledged) == NTASI_AGX_ERR_ARGUMENT,
          "published-but-unsent DestroyContext cannot claim acknowledgement");
    check(ntasi_agx_devctrl_destroy_mark_sent(&transaction) == NTASI_AGX_OK &&
              transaction.state == NTASI_AGX_DEVCTRL_DESTROY_SENT,
          "accepted DestroyContext crosses irreversible sent boundary");
    check(ntasi_agx_devctrl_destroy_observe(
              &live, &transaction, &acknowledged) == NTASI_AGX_OK &&
              !acknowledged &&
              transaction.state == NTASI_AGX_DEVCTRL_DESTROY_SENT,
          "timeout observation retains exact sent transaction for retry");
    /* A retry after timeout may only observe the original transaction. It
     * cannot publish or mark it sent a second time. */
    check(ntasi_agx_devctrl_destroy_publish(&live, &transaction) ==
              NTASI_AGX_ERR_ARGUMENT &&
              ntasi_agx_devctrl_destroy_mark_sent(&transaction) ==
              NTASI_AGX_ERR_ARGUMENT,
          "irreversible timeout retry cannot enqueue duplicate destroy");
    state[NTASI_AGX_CHANSTATE_RPTR] = 1u;
    check(ntasi_agx_devctrl_destroy_observe(
              &live, &transaction, &acknowledged) == NTASI_AGX_OK &&
              acknowledged &&
              transaction.state == NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED,
          "firmware rptr is the sole DestroyContext retirement licence");
}

/* --------------------------------------------------------------------
 * Microsequence op headers (microsequence.py:897-909; fw/microseq.rs:21-40,64-71,111)
 * -------------------------------------------------------------------- */

static void test_microseq(void)
{
    check(ntasi_agx_microseq_end_word() == 0x40000018u, "microseq end/retire-stamp word");

    check(ntasi_agx_microseq_waitidle_word(NTASI_AGX_PIPE_FRAGMENT) ==
              (0x00000001u | (0x100u << 8)),
          "waitidle fragment");
    check(ntasi_agx_microseq_waitidle_word(NTASI_AGX_PIPE_VERTEX) == (0x00000001u | (0x1u << 8)),
          "waitidle vertex");
    check(ntasi_agx_microseq_waitidle_word(NTASI_AGX_PIPE_COMPUTE) ==
              (0x00000001u | (0x8000u << 8)),
          "waitidle compute");
    /* Out-of-range pipe fails closed (arg 0) instead of reading OOB. */
    check(ntasi_agx_microseq_waitidle_word(0xffu) == 0x00000001u, "waitidle invalid pipe");
}

/* --------------------------------------------------------------------
 * Event Flag firing bitmap decode (channels.py:352-358)
 * -------------------------------------------------------------------- */

static void test_event_flag_slots(void)
{
    uint32_t firing[4] = {0, 0, 0, 0};
    uint8_t slots[128];
    unsigned n;

    firing[0] = (1u << 0) | (1u << 1); /* slots 0, 1 */
    firing[1] = 1u << 31;              /* slot 63 */
    firing[2] = 1u << 0;               /* slot 64 */
    firing[3] = 1u << 31;              /* slot 127 */

    n = ntasi_agx_event_flag_slots(firing, slots);
    check(n == 5u, "event_flag_slots count");
    check(slots[0] == 0 && slots[1] == 1 && slots[2] == 63 && slots[3] == 64 && slots[4] == 127,
          "event_flag_slots values ascending");

    uint32_t none[4] = {0, 0, 0, 0};
    n = ntasi_agx_event_flag_slots(none, slots);
    check(n == 0u, "event_flag_slots none set");

    uint32_t all[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    n = ntasi_agx_event_flag_slots(all, slots);
    check(n == 128u, "event_flag_slots all set");
    check(slots[0] == 0 && slots[127] == 127, "event_flag_slots all set range");
}

static void put_u32le_test(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void test_event_message_decode(void)
{
    uint8_t message[NTASI_AGX_EVENT_MSG_SIZE];
    struct ntasi_agx_event_message decoded;

    memset(message, 0, sizeof(message));
    put_u32le_test(message, NTASI_AGX_EVENT_FLAG);
    put_u32le_test(message + 0x04, 0x80000001u);
    put_u32le_test(message + 0x08, 0x00000002u);
    put_u32le_test(message + 0x0c, 0x00000004u);
    put_u32le_test(message + 0x10, 0x00000008u);
    check(ntasi_agx_decode_event_message(message, sizeof(message), &decoded) ==
              NTASI_AGX_OK,
          "decode Event Flag");
    check(decoded.kind == NTASI_AGX_EVENT_FLAG && decoded.firing[0] == 0x80000001u &&
              decoded.firing[1] == 2 && decoded.firing[2] == 4 && decoded.firing[3] == 8,
          "Event Flag firing words preserve wire order");

    memset(message, 0, sizeof(message));
    put_u32le_test(message, NTASI_AGX_EVENT_TIMEOUT);
    put_u32le_test(message + 0x04, 0x55667788u);
    put_u32le_test(message + 0x08, 0x11223344u);
    put_u32le_test(message + 0x0c, 0xffffffffu);
    check(ntasi_agx_decode_event_message(message, sizeof(message), &decoded) ==
              NTASI_AGX_OK && decoded.kind == NTASI_AGX_EVENT_TIMEOUT &&
              decoded.timeout_counter == 0x55667788u &&
              decoded.timeout_unk == 0x11223344u && decoded.timeout_slot == -1,
          "decode Event Timeout counter, unknown word, and signed slot");

    memset(message, 0, sizeof(message));
    put_u32le_test(message, NTASI_AGX_EVENT_GROW_TVB);
    put_u32le_test(message + 0x04, 3);
    put_u32le_test(message + 0x08, 9);
    put_u32le_test(message + 0x0c, 17);
    check(ntasi_agx_decode_event_message(message, sizeof(message), &decoded) ==
              NTASI_AGX_OK && decoded.kind == NTASI_AGX_EVENT_GROW_TVB &&
              decoded.grow_vm_id == 3 && decoded.grow_buffer_id == 9 &&
              decoded.grow_counter == 17,
          "decode Event GrowTVB");

    memset(message, 0, sizeof(message));
    put_u32le_test(message, NTASI_AGX_EVENT_CHANNEL_ERROR);
    put_u32le_test(message + 0x04, 2);
    put_u32le_test(message + 0x08, NTASI_AGX_PIPE_COMPUTE);
    put_u32le_test(message + 0x0c, 71);
    put_u32le_test(message + 0x10, 0x47000300u);
    check(ntasi_agx_decode_event_message(message, sizeof(message), &decoded) ==
              NTASI_AGX_OK && decoded.kind == NTASI_AGX_EVENT_CHANNEL_ERROR &&
              decoded.channel_error_type == 2 &&
              decoded.channel_pipe_type == NTASI_AGX_PIPE_COMPUTE &&
              decoded.channel_event_slot == 71 &&
              decoded.channel_event_value == 0x47000300u,
          "decode Event ChannelError retained payload");
    put_u32le_test(message, 0x55u);
    check(ntasi_agx_decode_event_message(message, sizeof(message), &decoded) ==
              NTASI_AGX_ERR_UNKNOWN_MESSAGE,
          "unknown Event discriminant fails closed");
    check(ntasi_agx_decode_event_message(message, sizeof(message) - 1, &decoded) ==
              NTASI_AGX_ERR_RANGE,
          "truncated Event record rejected");
    check(ntasi_agx_decode_event_message(NULL, sizeof(message), &decoded) ==
              NTASI_AGX_ERR_ARGUMENT,
          "null Event record rejected");
}

int main(void)
{
    test_messages();
    test_ring_math();
    test_channel_geom();
    test_stamps();
    test_barrier_golden();
    test_run_cmdqueue();
    test_device_control_initialize();
    test_device_control_recover_channel();
    test_device_control_destroy_context();
    test_microseq();
    test_event_flag_slots();
    test_event_message_decode();
    printf("agx-cmdstream: channels/doorbells/stamps/work-commands contract passed\n");
    return 0;
}
