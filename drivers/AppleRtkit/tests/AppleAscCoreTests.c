/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleAscCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_WORDS (0x9000u / sizeof(uint32_t))
#define WRITE_LOG_CAPACITY 8u

struct write_log {
    uint32_t offset;
    uint64_t value;
    bool wide;
};

struct fake_asc {
    uint32_t words[FAKE_WORDS];
    uint64_t recv_payload;
    uint64_t recv_endpoint;
    struct write_log writes[WRITE_LOG_CAPACITY];
    unsigned int write_count;
    unsigned int service_count;
    unsigned int send_release_after;
    unsigned int read_barriers;
    unsigned int write_barriers;
    bool cpu_stop_stuck;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-asc: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t fake_cpu_read32(void *opaque, uint32_t offset)
{
    struct fake_asc *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "CPU MMIO read offset");
    return fake->words[offset / 4u];
}

static uint32_t fake_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fake_asc *fake = opaque;

    check((offset & 3u) == 0 && offset / 4u < FAKE_WORDS,
          "mailbox 32-bit MMIO read in range");
    return fake->words[offset / 4u];
}

static uint64_t fake_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fake_asc *fake = opaque;

    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return fake->recv_payload;
    if (offset == NTASI_ASC_MBOX_I2A_RECV1)
        return fake->recv_endpoint;
    check(0, "64-bit MMIO read uses receive registers");
    return 0;
}

static void log_write(struct fake_asc *fake, uint32_t offset,
                      uint64_t value, bool wide)
{
    check(fake->write_count < WRITE_LOG_CAPACITY, "MMIO write log capacity");
    fake->writes[fake->write_count++] = (struct write_log){
        .offset = offset,
        .value = value,
        .wide = wide,
    };
}

static void fake_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fake_asc *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "CPU MMIO write offset");
    if (fake->cpu_stop_stuck &&
        (value & NTASI_ASC_CPU_CONTROL_START) == 0)
        value |= NTASI_ASC_CPU_CONTROL_START;
    fake->words[offset / 4u] = value;
    log_write(fake, offset, value, false);
}

static void fake_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    log_write(opaque, offset, value, true);
}

static void fake_read_barrier(void *opaque)
{
    ((struct fake_asc *)opaque)->read_barriers++;
}

static void fake_write_barrier(void *opaque)
{
    ((struct fake_asc *)opaque)->write_barriers++;
}

static void fake_service(void *opaque)
{
    struct fake_asc *fake = opaque;

    fake->service_count++;
    if (fake->send_release_after != 0 &&
        fake->service_count >= fake->send_release_after)
        fake->words[NTASI_ASC_MBOX_A2I_CONTROL / 4u] &=
            ~NTASI_ASC_MBOX_CONTROL_FULL;
}

static const struct ntasi_asc_ops g_ops = {
    .cpu_read32 = fake_cpu_read32,
    .cpu_write32 = fake_cpu_write32,
    .mailbox_read32 = fake_mailbox_read32,
    .mailbox_read64 = fake_mailbox_read64,
    .mailbox_write64 = fake_mailbox_write64,
    .dma_read_barrier = fake_read_barrier,
    .dma_write_barrier = fake_write_barrier,
    .service = fake_service,
};

static void test_register_contract(void)
{
    check(NTASI_ASC_CPU_CONTROL == 0x44u, "CPU control offset");
    check(NTASI_ASC_MBOX_A2I_CONTROL == 0x110u, "ASC-v4 A2I control offset");
    check(NTASI_ASC_MBOX_I2A_CONTROL == 0x114u, "ASC-v4 I2A control offset");
    check(NTASI_T8015_MBOX_A2I_CONTROL == 0x108u, "T8015 A2I control offset");
    check(NTASI_T8015_MBOX_I2A_CONTROL == 0x10cu, "T8015 I2A control offset");
    check(NTASI_ASC_MBOX_A2I_SEND0 == 0x800u, "A2I payload offset");
    check(NTASI_ASC_MBOX_A2I_SEND1 == 0x808u, "A2I endpoint offset");
    check(NTASI_ASC_MBOX_I2A_RECV0 == 0x830u, "I2A payload offset");
    check(NTASI_ASC_MBOX_I2A_RECV1 == 0x838u, "I2A endpoint offset");
    check(NTASI_ASC_MBOX_CONTROL_FULL == 0x10000u, "mailbox full bit");
    check(NTASI_ASC_MBOX_CONTROL_EMPTY == 0x20000u, "mailbox empty bit");
}

static void test_t8015_variant(void)
{
    struct ntasi_asc_transport transport;
    struct fake_asc fake;

    memset(&fake, 0, sizeof(fake));
    fake.words[NTASI_T8015_MBOX_A2I_CONTROL / 4u] =
        NTASI_ASC_MBOX_CONTROL_FULL;
    fake.words[NTASI_ASC_MBOX_A2I_CONTROL / 4u] = 0;
    check(ntasi_asc_init_variant(&transport, &g_ops, &ntasi_asc_hw_t8015,
                                 &fake, 1) == 0,
          "T8015 transport initializes");
    check(!ntasi_asc_can_send(&transport),
          "T8015 uses its distinct A2I control offset");
    fake.words[NTASI_T8015_MBOX_I2A_CONTROL / 4u] =
        NTASI_ASC_MBOX_CONTROL_EMPTY;
    check(!ntasi_asc_can_receive(&transport),
          "T8015 uses its distinct I2A control offset");
}

static void test_cpu_control(void)
{
    struct ntasi_asc_transport transport;
    struct fake_asc fake;

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 4) == 0,
          "transport initializes");
    fake.words[NTASI_ASC_CPU_CONTROL / 4u] = 0x200u;
    ntasi_asc_cpu_start(&transport);
    check(fake.words[NTASI_ASC_CPU_CONTROL / 4u] == 0x210u,
          "CPU start preserves unrelated bits");
    check(ntasi_asc_cpu_running(&transport), "CPU running state detected");
    ntasi_asc_cpu_stop(&transport);
    check(fake.words[NTASI_ASC_CPU_CONTROL / 4u] == 0x200u,
          "CPU stop clears only START");
}

static void test_bounded_cpu_stop(void)
{
    struct ntasi_asc_transport transport;
    struct fake_asc fake;

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 8) == NTASI_ASC_OK,
          "bounded stop init");
    fake.words[NTASI_ASC_CPU_CONTROL / 4u] =
        0x200u | NTASI_ASC_CPU_CONTROL_START;
    check(ntasi_asc_cpu_stop_bounded(&transport, 3) == NTASI_ASC_OK,
          "running CPU stops after the requested settle interval");
    check(fake.service_count == 3,
          "successful CPU stop observes the full settle interval");
    check(fake.words[NTASI_ASC_CPU_CONTROL / 4u] == 0x200u,
          "bounded CPU stop preserves unrelated control bits");

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 4) == NTASI_ASC_OK,
          "stuck stop init");
    fake.words[NTASI_ASC_CPU_CONTROL / 4u] =
        0x200u | NTASI_ASC_CPU_CONTROL_START;
    fake.cpu_stop_stuck = true;
    check(ntasi_asc_cpu_stop_bounded(&transport, 2) ==
              NTASI_ASC_ERR_STOP_TIMEOUT,
          "CPU that rejects stop returns an explicit timeout");
    check(fake.service_count == 4,
          "stuck CPU stop is bounded by the transport poll limit");

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 4) == NTASI_ASC_OK,
          "already-stopped init");
    fake.words[NTASI_ASC_CPU_CONTROL / 4u] = 0x200u;
    check(ntasi_asc_cpu_stop_bounded(&transport, 2) == NTASI_ASC_OK,
          "already-stopped CPU needs no recovery");
    check(fake.service_count == 0 && fake.write_count == 0,
          "already-stopped CPU is left untouched");
    check(ntasi_asc_cpu_stop_bounded(&transport, 5) ==
              NTASI_ASC_ERR_ARGUMENT,
          "settle interval cannot exceed the bounded poll limit");
}

static void test_send_and_timeout(void)
{
    struct ntasi_asc_transport transport;
    struct ntasi_asc_message message = {
        .payload = UINT64_C(0x1122334455667788),
        .endpoint = 0x20,
    };
    struct fake_asc fake;

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 4) == 0, "send init");
    fake.words[NTASI_ASC_MBOX_A2I_CONTROL / 4u] =
        NTASI_ASC_MBOX_CONTROL_FULL;
    fake.send_release_after = 3;
    check(ntasi_asc_send(&transport, &message) == 0,
          "send waits for mailbox space");
    check(fake.service_count == 3, "send used bounded service polling");
    check(fake.write_barriers == 1, "send publishes through DMA write barrier");
    check(fake.write_count == 2 &&
              fake.writes[0].offset == NTASI_ASC_MBOX_A2I_SEND0 &&
              fake.writes[0].value == message.payload && fake.writes[0].wide,
          "payload written first");
    check(fake.writes[1].offset == NTASI_ASC_MBOX_A2I_SEND1 &&
              fake.writes[1].value == message.endpoint && fake.writes[1].wide,
          "endpoint written second");

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 2) == 0, "timeout init");
    fake.words[NTASI_ASC_MBOX_A2I_CONTROL / 4u] =
        NTASI_ASC_MBOX_CONTROL_FULL;
    check(ntasi_asc_send(&transport, &message) == NTASI_ASC_ERR_SEND_TIMEOUT,
          "permanently full mailbox times out");
    check(fake.service_count == 2 && fake.write_count == 0,
          "timeout neither over-polls nor writes");
}

static void test_receive(void)
{
    struct ntasi_asc_transport transport;
    struct ntasi_asc_message message;
    struct fake_asc fake;

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&transport, &g_ops, &fake, 4) == 0, "receive init");
    fake.words[NTASI_ASC_MBOX_I2A_CONTROL / 4u] =
        NTASI_ASC_MBOX_CONTROL_EMPTY;
    check(ntasi_asc_receive(&transport, &message) == NTASI_ASC_NO_MESSAGE,
          "empty mailbox is non-blocking");
    check(fake.read_barriers == 0, "empty receive has no data barrier");

    fake.words[NTASI_ASC_MBOX_I2A_CONTROL / 4u] = 0;
    fake.recv_payload = UINT64_C(0xaabbccddeeff0011);
    fake.recv_endpoint = 0x2a;
    check(ntasi_asc_receive(&transport, &message) == 0,
          "available mailbox message received");
    check(message.payload == fake.recv_payload && message.endpoint == 0x2a,
          "receive preserves payload and endpoint");
    check(fake.read_barriers == 1, "receive completes through DMA read barrier");
}

int main(void)
{
    test_register_contract();
    test_t8015_variant();
    test_cpu_control();
    test_bounded_cpu_stop();
    test_send_and_timeout();
    test_receive();
    puts("apple-asc: CPU control + bounded mailbox transport passed");
    return 0;
}
