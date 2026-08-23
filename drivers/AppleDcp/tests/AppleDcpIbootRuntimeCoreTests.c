/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * iBoot command/reply contract tests with a fake AFK transport.
 *
 * In particular, m1n1's afk_epic_command accepts retcode-zero write-only
 * replies with rxlen == 0, and iboot.py defines the rx header's length as
 * the total message size.  Both details are hardware-significant: POWER is
 * the first write-only command issued by AppleDisplay takeover.
 */
#include "../AppleDcpIbootRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_BUFFER_SIZE 64u

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-iboot-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

struct fixture {
    struct asi_dcp_iboot_runtime runtime;
    struct asi_dcp_afk_transport afk;
    uint8_t tx[TEST_BUFFER_SIZE];
    uint8_t rx[TEST_BUFFER_SIZE];
    uint8_t reply[NTASI_EPIC_CMD_MSG_SIZE];
    uint64_t reply_dva;
    uint32_t reply_rx_length;
    uint32_t reply_header_op;
    uint32_t reply_header_length;
    int32_t reply_retcode;
    unsigned int tx_count;
    unsigned int ack_count;
    unsigned int read_barriers;
    unsigned int write_barriers;
};

static struct fixture *g_fixture;

static void build_reply(struct fixture *fixture)
{
    size_t sub_base = offsetof(struct ntasi_epic_cmd_msg, sub);
    size_t cmd_base = offsetof(struct ntasi_epic_cmd_msg, cmd);
    size_t index;

    (void)ntasi_epic_cmd_pack(
        1, ASI_DCP_IB_SUBTYPE, 0, 0, fixture->reply_dva,
        fixture->reply_rx_length, fixture->reply);
    fixture->reply[sub_base +
                   offsetof(struct ntasi_epic_sub_hdr, category)] =
        NTASI_EPIC_CAT_REPLY;
    put_u32le(fixture->reply + cmd_base +
                  offsetof(struct ntasi_epic_cmd, retcode),
              (uint32_t)fixture->reply_retcode);

    if (fixture->reply_rx_length >= ASI_DCP_IB_RXHDR_SIZE) {
        put_u32le(fixture->rx, fixture->reply_header_op);
        put_u32le(fixture->rx + 4, fixture->reply_header_length);
        for (index = ASI_DCP_IB_RXHDR_SIZE;
             index < fixture->reply_rx_length && index < sizeof(fixture->rx);
             index++) {
            fixture->rx[index] = (uint8_t)(0xa0u + index);
        }
    }
}

static int fake_pump(void *opaque)
{
    (void)opaque;
    return 0;
}

static void fake_read_barrier(void *opaque)
{
    struct fixture *fixture = opaque;
    fixture->read_barriers++;
}

static void fake_write_barrier(void *opaque)
{
    struct fixture *fixture = opaque;
    fixture->write_barriers++;
}

static void prepare(struct fixture *fixture)
{
    static const struct asi_dcp_iboot_runtime_ops ops = {
        .pump = fake_pump,
        .read_barrier = fake_read_barrier,
        .write_barrier = fake_write_barrier,
    };

    memset(fixture, 0, sizeof(*fixture));
    fixture->afk.afk.state = NTASI_AFK_STATE_STARTED;
    fixture->runtime.afk = &fixture->afk;
    fixture->runtime.ops = ops;
    fixture->runtime.opaque = fixture;
    fixture->runtime.poll_limit = 2;
    fixture->runtime.channel = 7;
    fixture->runtime.service_ready = 1;
    fixture->runtime.buffers_ready = 1;
    fixture->runtime.tx.iova = UINT64_C(0x100000);
    fixture->runtime.tx.mapped_length = sizeof(fixture->tx);
    fixture->runtime.tx.allocation.cpu_address = fixture->tx;
    fixture->runtime.tx.allocation.size = sizeof(fixture->tx);
    fixture->runtime.rx.iova = UINT64_C(0x200000);
    fixture->runtime.rx.mapped_length = sizeof(fixture->rx);
    fixture->runtime.rx.allocation.cpu_address = fixture->rx;
    fixture->runtime.rx.allocation.size = sizeof(fixture->rx);
    fixture->reply_dva = fixture->runtime.rx.iova;
    g_fixture = fixture;
}

/* ---- Fake dependencies used by AppleDcpIbootRuntimeCore ---- */

int asi_dcp_afk_transport_tx(
    struct asi_dcp_afk_transport *transport, uint32_t channel,
    uint32_t type, const void *payload, uint32_t payload_size)
{
    (void)transport;
    (void)payload;
    check(g_fixture != NULL, "fixture installed");
    check(channel == g_fixture->runtime.channel, "command channel");
    check(type == NTASI_EPIC_TYPE_COMMAND, "command EPIC type");
    check(payload_size == NTASI_EPIC_CMD_MSG_SIZE, "command descriptor size");
    g_fixture->tx_count++;
    build_reply(g_fixture);
    return NTASI_AFK_RUNTIME_OK;
}

int asi_dcp_afk_transport_rx_peek(
    struct asi_dcp_afk_transport *transport,
    struct ntasi_afk_runtime_entry *entry)
{
    (void)transport;
    entry->payload = g_fixture->reply;
    entry->size = sizeof(g_fixture->reply);
    entry->channel = g_fixture->runtime.channel;
    entry->type = NTASI_EPIC_TYPE_REPLY;
    return NTASI_AFK_RUNTIME_DATA_READY;
}

int asi_dcp_afk_transport_rx_ack(struct asi_dcp_afk_transport *transport)
{
    (void)transport;
    g_fixture->ack_count++;
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_dart_handoff_map_pages(
    struct ntasi_dart_handoff_runtime *runtime,
    const uint64_t *physical_pages, size_t page_count, uint64_t *iova)
{
    (void)runtime;
    (void)physical_pages;
    (void)page_count;
    (void)iova;
    return NTASI_DART_HANDOFF_ERR_STATE;
}

int ntasi_dart_handoff_unmap(struct ntasi_dart_handoff_runtime *runtime,
                             uint64_t iova, uint64_t length)
{
    (void)runtime;
    (void)iova;
    (void)length;
    return NTASI_DART_HANDOFF_ERR_STATE;
}

int asi_dcp_service_announcement_parse(
    const uint8_t *payload, size_t payload_size,
    struct asi_dcp_service_announcement *announcement)
{
    (void)payload;
    (void)payload_size;
    (void)announcement;
    return ASI_DCP_SERVICE_ERR_WIRE;
}

static void test_no_response_zero_length(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    prepare(&fixture);
    fixture.reply_rx_length = 0;
    (void)asi_dcp_ib_set_power_pack(true, request);
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_OK,
          "write-only rxlen=0 succeeds");
    check(fixture.tx_count == 1 && fixture.ack_count == 1,
          "write-only reply transmitted and acknowledged");
    check(fixture.write_barriers == 1 && fixture.read_barriers == 0,
          "zero-length reply needs no read barrier");
}

static void test_no_response_optional_header(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    prepare(&fixture);
    fixture.reply_rx_length = ASI_DCP_IB_RXHDR_SIZE;
    fixture.reply_header_op = ASI_DCP_IB_OP_SET_POWER;
    fixture.reply_header_length = ASI_DCP_IB_RXHDR_SIZE;
    (void)asi_dcp_ib_set_power_pack(true, request);
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_OK,
          "write-only exact optional header succeeds");
    check(fixture.read_barriers == 1, "optional header read barrier");

    prepare(&fixture);
    fixture.reply_rx_length = ASI_DCP_IB_RXHDR_SIZE;
    fixture.reply_header_op = ASI_DCP_IB_OP_SET_SURFACE;
    fixture.reply_header_length = ASI_DCP_IB_RXHDR_SIZE;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL,
          "write-only wrong reply op rejected");

    prepare(&fixture);
    fixture.reply_rx_length = ASI_DCP_IB_RXHDR_SIZE + 1u;
    fixture.reply_header_op = ASI_DCP_IB_OP_SET_POWER;
    fixture.reply_header_length = ASI_DCP_IB_RXHDR_SIZE + 1u;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL,
          "write-only response body rejected");
}

static void test_response_total_length(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    uint8_t response[ASI_DCP_IB_RXHDR_SIZE + ASI_DCP_GET_HPD_RESP_SIZE];
    size_t response_size = SIZE_MAX;

    prepare(&fixture);
    fixture.reply_rx_length = sizeof(response);
    fixture.reply_header_op = ASI_DCP_IB_OP_GET_HPD;
    fixture.reply_header_length = sizeof(response);
    (void)asi_dcp_ib_get_hpd_pack(request);
    check(asi_dcp_iboot_runtime_command(
              &fixture.runtime, ASI_DCP_IB_OP_GET_HPD, request,
              sizeof(request), response, sizeof(response), &response_size) ==
              ASI_DCP_IBOOT_RUNTIME_OK,
          "response with total length succeeds");
    check(response_size == sizeof(response), "complete response size");
    check(response[ASI_DCP_IB_RXHDR_SIZE] ==
              (uint8_t)(0xa0u + ASI_DCP_IB_RXHDR_SIZE),
          "response body copied");

    prepare(&fixture);
    fixture.reply_rx_length = sizeof(response);
    fixture.reply_header_op = ASI_DCP_IB_OP_GET_HPD;
    fixture.reply_header_length = ASI_DCP_GET_HPD_RESP_SIZE;
    response_size = SIZE_MAX;
    check(asi_dcp_iboot_runtime_command(
              &fixture.runtime, ASI_DCP_IB_OP_GET_HPD, request,
              sizeof(request), response, sizeof(response), &response_size) ==
              ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL,
          "legacy body-length interpretation rejected");
    check(response_size == 0, "failed response publishes no bytes");
}

static void test_reply_descriptor_validation(void)
{
    struct fixture fixture;
    uint8_t request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    (void)asi_dcp_ib_set_power_pack(true, request);
    prepare(&fixture);
    fixture.reply_rx_length = 0;
    fixture.reply_dva = 0;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_RANGE,
          "zero-length reply still validates RX DVA");

    prepare(&fixture);
    fixture.reply_rx_length = 0;
    fixture.reply_retcode = -1;
    check(asi_dcp_iboot_runtime_command_no_response(
              &fixture.runtime, ASI_DCP_IB_OP_SET_POWER, request,
              sizeof(request)) == ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE,
          "write-only firmware error retained");
    check(fixture.ack_count == 1, "firmware-error reply acknowledged");
}

int main(void)
{
    test_no_response_zero_length();
    test_no_response_optional_header();
    test_response_total_length();
    test_reply_descriptor_validation();
    printf("apple-dcp-iboot-runtime: PASS\n");
    return 0;
}
