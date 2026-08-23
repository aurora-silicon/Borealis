/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host tests for the ported USB4 router config-channel codec and USB3 tunnel
 * encoder.
 *
 * These files and these assertions were MOVED here from
 * `mu/.../AppleUsb4BringupDxe`, where they were host-tested but had no `.inf`
 * and no DSC/FDF reference -- i.e. they could not execute anywhere. The guest
 * driver is their actual consumer.
 *
 * The move applied a mechanical `ntasi_usb4_` -> `ntasi_usb4_` rename to match the
 * guest driver's convention. This suite is what proves that rename correct: it
 * is the original coverage, unchanged in substance, and it either passes or the
 * rename broke something. That is the whole reason the tests came across in the
 * same commit as the code.
 *
 * Assertions about the ACIO bring-up sequence and the NHI ring codec were NOT
 * carried over. `AppleUsb4AcioCore` and `AppleUsb4NhiCore` cover that ground
 * with their own tests, and duplicating it here would mean two sets of
 * constants to keep in agreement instead of one. Worth recording, though, that
 * the two implementations AGREE where they overlap: the Mu core's
 * `nhi_ring_desc(base, 3, tx)` is `base + 0x1c000` == 0x10000 + 3 * 0x4000, and
 * its `nhi_ring_irq_bit(2, 12, rx)` is bit 14 == 2 + 12. Independent derivation,
 * same stride, same TX-then-RX interrupt order.
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../AppleUsb4RouterCore.h"
#include "../AppleUsb4TunnelCore.h"

struct fake_caps {
    uint32_t words[0x10000][2];
};

struct fake_tunnel {
    uint64_t now;
    uint32_t events[16];
    size_t event_count;
    int fail_tx;
    int fail_rx;
    int fail_up;
    int fail_down;
};

struct fake_router {
    uint32_t events[8];
    size_t count;
};

static int router_read(void *ctx, uint64_t route, uint8_t port,
                       uint8_t space, uint16_t offset, uint32_t *value) {
    struct fake_router *fake = ctx;
    assert(route == 0 && port == 0 && space == NTASI_USB4_CFG_SWITCH &&
           offset == NTASI_USB4_ROUTER_CS_5);
    fake->events[fake->count++] = 0x10000000u | offset;
    *value = 0;
    return 0;
}
static int router_write(void *ctx, uint64_t route, uint8_t port,
                        uint8_t space, uint16_t offset, uint32_t value) {
    struct fake_router *fake = ctx;
    assert(route == 0 && port == 0 && space == NTASI_USB4_CFG_SWITCH &&
           offset == NTASI_USB4_ROUTER_CS_5);
    fake->events[fake->count++] = value;
    return 0;
}
static int router_poll(void *ctx, uint64_t route, uint8_t port,
                       uint8_t space, uint16_t offset, uint32_t value,
                       uint32_t mask) {
    struct fake_router *fake = ctx;
    assert(route == 0 && port == 0 && space == NTASI_USB4_CFG_SWITCH &&
           offset == NTASI_USB4_ROUTER_CS_6 && value == mask);
    fake->events[fake->count++] = value;
    return 0;
}

static const struct ntasi_usb4_router_ops router_ops = {
    .read32 = router_read, .write32 = router_write, .poll32 = router_poll,
};

static int tunnel_tmu(void *ctx, uint32_t mode) {
    struct fake_tunnel *fake = ctx;
    assert(mode == 1);
    fake->events[fake->event_count++] = 1;
    return 0;
}
static int tunnel_path_activate(
    void *ctx, enum ntasi_usb4_usb3_path path,
    const struct ntasi_usb4_usb3_path_config *config) {
    struct fake_tunnel *fake = ctx;
    assert(config->source_hop == 8 && config->destination_hop == 8 &&
           config->path_type == (path == NTASI_USB4_USB3_PATH_TX ? 8 : 7) &&
           config->priority == 3 && config->weight == 3 &&
           config->source_initial_credits == 2 &&
           config->initial_credits == 14 &&
           config->destination_initial_credits == 14 &&
           config->counter_enable == 7 &&
           config->ingress_flow_control == 7 &&
           config->egress_flow_control == 3 &&
           config->routing_options == 0x17 && config->credit_options == 4);
    fake->events[fake->event_count++] = 0x10u + path;
    return path == NTASI_USB4_USB3_PATH_TX ? fake->fail_tx : fake->fail_rx;
}
static int tunnel_path_deactivate(void *ctx, enum ntasi_usb4_usb3_path path) {
    struct fake_tunnel *fake = ctx;
    fake->events[fake->event_count++] = 0x20u + path;
    return 0;
}
static int tunnel_find_cap(void *ctx, uint64_t route, uint8_t port,
                           uint16_t capability, uint16_t *offset) {
    struct fake_tunnel *fake = ctx;
    assert(capability == NTASI_USB4_USB3_ADAPTER_CAPABILITY);
    assert((route == 0 && port == 2) || (route == 1 && port == 3));
    fake->events[fake->event_count++] = route == 0 ? 0x42 : 0x43;
    *offset = 4;
    return 0;
}
static int tunnel_adapter(void *ctx, uint64_t route, uint8_t port,
                          uint16_t capability_offset, int upstream, int enable,
                          uint32_t value, uint32_t mask) {
    struct fake_tunnel *fake = ctx;
    assert(capability_offset == 4);
    assert((upstream && route == 0 && port == 2) ||
           (!upstream && route == 1 && port == 3));
    assert(mask == NTASI_USB4_USB3_ADAPTER_MASK);
    assert(value == (enable ? NTASI_USB4_USB3_ADAPTER_ENABLE
                            : NTASI_USB4_USB3_ADAPTER_DISABLE));
    fake->events[fake->event_count++] = 0x30u + (upstream ? 2u : 0u) +
                                        (enable ? 1u : 0u);
    return enable && (upstream ? fake->fail_up : fake->fail_down);
}
static uint64_t tunnel_now(void *ctx) { return ((struct fake_tunnel *)ctx)->now; }

static const struct ntasi_usb4_usb3_ops tunnel_ops = {
    .set_minimum_tmu_mode = tunnel_tmu,
    .path_activate = tunnel_path_activate,
    .path_deactivate = tunnel_path_deactivate,
    .adapter_find_capability = tunnel_find_cap,
    .adapter_enable = tunnel_adapter,
    .now_us = tunnel_now,
};

static int read_cap(void *ctx, uint64_t route, uint8_t space,
                    uint16_t offset, uint8_t length, uint32_t *words) {
    struct fake_caps *caps = ctx;
    assert(route == 0 && space == NTASI_USB4_CFG_SWITCH && length == 2);
    words[0] = caps->words[offset][0];
    words[1] = caps->words[offset][1];
    return 0;
}

static void make_reply(uint8_t *packet, size_t length) {
    packet[0] |= 0x80;
    uint32_t crc = ntasi_usb4_crc32c(packet, length - NTASI_USB4_CFG_CRC_SIZE);
    packet[length - 4] = (uint8_t)(crc >> 24);
    packet[length - 3] = (uint8_t)(crc >> 16);
    packet[length - 2] = (uint8_t)(crc >> 8);
    packet[length - 1] = (uint8_t)crc;
}

int main(void) {
    struct fake_router router = {0};
    assert(ntasi_usb4_router_configure(&router_ops, &router, 0, 1) ==
           NTASI_USB4_CFG_OK);
    assert(router.count == 5 && router.events[0] == NTASI_USB4_ROUTER_READY &&
           router.events[1] == 0x10000005 &&
           router.events[2] == NTASI_USB4_ROUTER_USB_TUNNELS &&
           router.events[3] ==
               (NTASI_USB4_ROUTER_USB_TUNNELS | NTASI_USB4_ROUTER_CV) &&
           router.events[4] == NTASI_USB4_ROUTER_CONFIG_ACK);

    struct ntasi_usb4_hop_fields hop = {
        .out_hop = 8, .counter = 5, .out_port = 3,
        .initial_credits = 14, .priority = 3, .weight = 3,
        .valid = 1, .egress_flow_control = 1,
        .ingress_flow_control = 1, .counter_enable = 1,
    };
    uint8_t hop_wire[8];
    assert(ntasi_usb4_hop_encode(hop_wire, &hop) == NTASI_USB4_TUNNEL_OK);
    assert(hop_wire[0] == 0x80 && hop_wire[1] == 0x1c &&
           hop_wire[2] == 0x18 && hop_wire[3] == 0x08);
    assert(hop_wire[4] == 0x03 && hop_wire[5] == 0x80 &&
           hop_wire[6] == 0x53 && hop_wire[7] == 0x03);
    hop.initial_credits = 0x80;
    assert(ntasi_usb4_hop_encode(hop_wire, &hop) ==
           NTASI_USB4_TUNNEL_ERR_ARGUMENT);

    struct fake_tunnel tunnel_fake = { .now = 1000 };
    struct ntasi_usb4_usb3_tunnel tunnel = {
        .ops = &tunnel_ops, .context = &tunnel_fake,
        .upstream_route = 0, .upstream_port = 2,
        .downstream_route = 1, .downstream_port = 3,
        .use_recommended_credits = 1,
    };
    assert(ntasi_usb4_usb3_tunnel_start(&tunnel) == NTASI_USB4_TUNNEL_PENDING);
    assert(tunnel_fake.event_count == 5 && tunnel_fake.events[0] == 1 &&
           tunnel_fake.events[1] == 0x10 && tunnel_fake.events[2] == 0x11 &&
           tunnel_fake.events[3] == 0x42 && tunnel_fake.events[4] == 0x33);
    tunnel_fake.now += NTASI_USB4_USB3_SETTLE_US - 1;
    assert(ntasi_usb4_usb3_tunnel_continue(&tunnel) == NTASI_USB4_TUNNEL_PENDING);
    assert(tunnel_fake.event_count == 5);
    tunnel_fake.now++;
    assert(ntasi_usb4_usb3_tunnel_continue(&tunnel) == NTASI_USB4_TUNNEL_OK);
    assert(tunnel_fake.events[5] == 0x43 && tunnel_fake.events[6] == 0x31);
    assert(ntasi_usb4_usb3_tunnel_stop(&tunnel) == NTASI_USB4_TUNNEL_OK);
    assert(tunnel_fake.events[7] == 0x30 && tunnel_fake.events[8] == 0x32 &&
           tunnel_fake.events[9] == 0x21 && tunnel_fake.events[10] == 0x20);

    struct fake_tunnel failed_tunnel_fake = { .now = 2000, .fail_down = 1 };
    struct ntasi_usb4_usb3_tunnel failed_tunnel = {
        .ops = &tunnel_ops, .context = &failed_tunnel_fake,
        .upstream_route = 0, .upstream_port = 2,
        .downstream_route = 1, .downstream_port = 3,
        .use_recommended_credits = 1,
    };
    assert(ntasi_usb4_usb3_tunnel_start(&failed_tunnel) ==
           NTASI_USB4_TUNNEL_PENDING);
    failed_tunnel_fake.now += NTASI_USB4_USB3_SETTLE_US;
    assert(ntasi_usb4_usb3_tunnel_continue(&failed_tunnel) ==
           NTASI_USB4_TUNNEL_ERR_ADAPTER);
    assert(!failed_tunnel.tx_attempted && !failed_tunnel.rx_attempted &&
           !failed_tunnel.upstream_attempted &&
           !failed_tunnel.downstream_attempted);

    struct fake_tunnel overflow_fake = { .now = UINT64_MAX - 10 };
    struct ntasi_usb4_usb3_tunnel overflow_tunnel = {
        .ops = &tunnel_ops, .context = &overflow_fake,
        .upstream_route = 0, .upstream_port = 2,
        .downstream_route = 1, .downstream_port = 3,
        .use_recommended_credits = 1,
    };
    assert(ntasi_usb4_usb3_tunnel_start(&overflow_tunnel) ==
           NTASI_USB4_TUNNEL_ERR_ARGUMENT);
    assert(!overflow_tunnel.tx_attempted && !overflow_tunnel.rx_attempted &&
           !overflow_tunnel.upstream_attempted);

    struct fake_tunnel partial_path_fake = { .fail_tx = 1 };
    struct ntasi_usb4_usb3_tunnel partial_path_tunnel = {
        .ops = &tunnel_ops, .context = &partial_path_fake,
        .upstream_route = 0, .upstream_port = 2,
        .downstream_route = 1, .downstream_port = 3,
        .use_recommended_credits = 1,
    };
    assert(ntasi_usb4_usb3_tunnel_start(&partial_path_tunnel) ==
           NTASI_USB4_TUNNEL_ERR_PATH);
    assert(partial_path_fake.event_count == 3 &&
           partial_path_fake.events[0] == 1 &&
           partial_path_fake.events[1] == 0x10 &&
           partial_path_fake.events[2] == 0x20 &&
           !partial_path_tunnel.tx_attempted);

    uint8_t packet[NTASI_USB4_CFG_HEADER_SIZE + 8 + NTASI_USB4_CFG_CRC_SIZE];
    size_t packet_size = 0;
    struct ntasi_usb4_cfg_address cfg = {
        .offset = 0x123, .length = 2, .port = 5,
        .space = NTASI_USB4_CFG_SWITCH, .sequence = 3,
    };
    const uint32_t payload[2] = { 0x11223344, 0xaabbccdd };
    assert(ntasi_usb4_cfg_encode_write(packet, sizeof(packet), 0x123456789ab,
                                    &cfg, payload, &packet_size) ==
           NTASI_USB4_CFG_OK);
    assert(packet_size == sizeof(packet));
    assert(packet[12] == 0x11 && packet[13] == 0x22 &&
           packet[14] == 0x33 && packet[15] == 0x44);
    uint32_t decoded[2] = {0};
    size_t decoded_count = 0;
    uint64_t decoded_route = 0;
    struct ntasi_usb4_cfg_address decoded_cfg = {0};
    assert(ntasi_usb4_cfg_decode(decoded, 2, packet, packet_size, 0,
                              &decoded_route, &decoded_cfg,
                              &decoded_count) == NTASI_USB4_CFG_OK);
    assert(decoded_route == 0x123456789ab && decoded_count == 2);
    assert(decoded_cfg.offset == cfg.offset && decoded_cfg.length == cfg.length &&
           decoded_cfg.port == cfg.port && decoded_cfg.space == cfg.space &&
           decoded_cfg.sequence == cfg.sequence);
    assert(decoded[0] == payload[0] && decoded[1] == payload[1]);
    packet[15] ^= 1;
    assert(ntasi_usb4_cfg_decode(decoded, 2, packet, packet_size, 0,
                              &decoded_route, &decoded_cfg,
                              &decoded_count) == NTASI_USB4_CFG_ERR_CRC);
    cfg.length = 4;
    assert(ntasi_usb4_cfg_encode_read(packet, sizeof(packet), 0, &cfg,
                                   &packet_size) == NTASI_USB4_CFG_OK);
    assert(packet_size == NTASI_USB4_CFG_HEADER_SIZE + NTASI_USB4_CFG_CRC_SIZE);
    assert(ntasi_usb4_cfg_decode(decoded, 2, packet, packet_size, 0,
                              &decoded_route, &decoded_cfg,
                              &decoded_count) == NTASI_USB4_CFG_OK);
    assert(decoded_count == 0 && decoded_cfg.length == 4);
    /* A real reply carries tb_cfg_header.unknown == 1 << 9, serialized as
     * bit 31 of the first wire dword, and the CRC covers that reply bit. */
    make_reply(packet, packet_size);
    assert(ntasi_usb4_cfg_decode(decoded, 2, packet, packet_size, 1,
                              &decoded_route, &decoded_cfg,
                              &decoded_count) == NTASI_USB4_CFG_OK);
    assert(decoded_route == 0);
    assert(ntasi_usb4_cfg_decode(decoded, 2, packet, packet_size, 0,
                              &decoded_route, &decoded_cfg,
                              &decoded_count) == NTASI_USB4_CFG_ERR_RESPONSE);
    assert(ntasi_usb4_cfg_decode_response(decoded, 2, packet, packet_size,
                                       NTASI_USB4_CFG_WRITE, 0, &cfg,
                                       &decoded_count) == NTASI_USB4_CFG_OK);
    assert(ntasi_usb4_cfg_decode_response(decoded, 2, packet, packet_size,
                                       NTASI_USB4_CFG_READ, 0, &cfg,
                                       &decoded_count) ==
           NTASI_USB4_CFG_ERR_RESPONSE);
    cfg.length = 2;
    assert(ntasi_usb4_cfg_encode_write(packet, sizeof(packet), 0, &cfg, payload,
                                    &packet_size) == NTASI_USB4_CFG_OK);
    /* A read response carries big-endian register dwords. */
    packet[12] = 0x11; packet[13] = 0x22;
    packet[14] = 0x33; packet[15] = 0x44;
    packet[16] = 0xaa; packet[17] = 0xbb;
    packet[18] = 0xcc; packet[19] = 0xdd;
    make_reply(packet, packet_size);
    assert(ntasi_usb4_cfg_decode_response(decoded, 2, packet, packet_size,
                                       NTASI_USB4_CFG_READ, 0, &cfg,
                                       &decoded_count) == NTASI_USB4_CFG_OK);
    assert(decoded_count == 2 && decoded[0] == payload[0]);
    const uint32_t raw_bit31[1] = { 0x00000080 };
    cfg.length = 1;
    assert(ntasi_usb4_cfg_encode_write_raw_host(packet, sizeof(packet), 0, &cfg,
                                              raw_bit31, &packet_size) ==
           NTASI_USB4_CFG_OK);
    assert(packet[12] == 0x80 && packet[13] == 0 &&
           packet[14] == 0 && packet[15] == 0);
    cfg.length = 64;
    assert(ntasi_usb4_cfg_encode_read(packet, sizeof(packet), 0, &cfg,
                                   &packet_size) == NTASI_USB4_CFG_ERR_ARGUMENT);

    struct fake_caps caps = {0};
    /* Short TMU at 0x10 -> long non-Apple VSE at 0x20 -> Apple VSE 0x123. */
    caps.words[0x10][0] = 0x20 | (NTASI_USB4_SWITCH_CAP_TMU << 8);
    caps.words[0x20][0] = NTASI_USB4_SWITCH_CAP_VSE << 8 | (0x44u << 16);
    caps.words[0x20][1] = 0x123;
    caps.words[0x123][0] = NTASI_USB4_SWITCH_CAP_VSE << 8 |
                           (NTASI_USB4_APPLE_VSE << 16) | (2u << 24);
    uint16_t cap_offset = 0;
    assert(ntasi_usb4_find_switch_vse(read_cap, &caps, 0, 0x10,
                                   NTASI_USB4_APPLE_VSE, &cap_offset) ==
           NTASI_USB4_CFG_OK);
    assert(cap_offset == 0x123);
    caps.words[0x123][0] = 0x123 | (NTASI_USB4_SWITCH_CAP_TMU << 8);
    assert(ntasi_usb4_find_switch_vse(read_cap, &caps, 0, 0x123,
                                   NTASI_USB4_APPLE_VSE, &cap_offset) ==
           NTASI_USB4_CFG_ERR_CAPABILITY);

    printf("Apple USB4 router/tunnel core tests: PASS\n");
    return 0;
}
