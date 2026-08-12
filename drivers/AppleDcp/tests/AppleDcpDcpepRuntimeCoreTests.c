/* SPDX-License-Identifier: MIT */
/*
 * Bounded synchronous dcpep runtime, exercised against a fake ASC mailbox.
 *
 * The property under test is the one that decides whether the J414s DCP
 * takeover can work at all: DCP interleaves its OWN callbacks with the AP's
 * outstanding calls on endpoint 0x37. Asahi dispatches both from the same
 * RTKit thread (drivers/gpu/drm/apple/iomfb.c:330-344). A runtime that
 * treated an inbound callback as a protocol error would fail every A407/A408
 * that provokes one -- and D589 swap_complete, the only present-completion
 * signal this hardware has, IS one of those callbacks.
 *
 * The mailbox fixture is modelled on
 * drivers/AppleRtkit/tests/AppleRtkitRuntimeCoreTests.c.
 */
#include "../AppleDcpDcpepRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MESSAGE_CAPACITY 64u
#define SHARED_BYTES 4096u

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-dcpep-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

/* ---- Fake ASC mailbox ---- */

struct fake_mailbox {
    uint32_t cpu_control;
    struct ntasi_asc_message incoming[MESSAGE_CAPACITY];
    unsigned int incoming_count;
    unsigned int incoming_head;
    struct ntasi_asc_message outgoing[MESSAGE_CAPACITY];
    unsigned int outgoing_count;
    uint64_t pending_payload;
    uint8_t shared[4][SHARED_BYTES];
};

static void enqueue(struct fake_mailbox *fake, uint8_t endpoint,
                    uint64_t payload)
{
    check(fake->incoming_count < MESSAGE_CAPACITY, "incoming queue capacity");
    fake->incoming[fake->incoming_count++] = (struct ntasi_asc_message){
        .payload = payload,
        .endpoint = endpoint,
    };
}

static uint32_t fake_cpu_read32(void *opaque, uint32_t offset)
{
    struct fake_mailbox *fake = opaque;

    if (offset == NTASI_ASC_CPU_STATUS)
        return (fake->cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0
                   ? NTASI_ASC_CPU_STATUS_RUNNING
                   : NTASI_ASC_CPU_STATUS_STOPPED;
    check(offset == NTASI_ASC_CPU_CONTROL, "CPU read offset");
    return fake->cpu_control;
}

static void fake_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fake_mailbox *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "CPU-control write");
    fake->cpu_control = value;
}

static uint32_t fake_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fake_mailbox *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_CONTROL)
        return 0;
    if (offset == NTASI_ASC_MBOX_I2A_CONTROL)
        return fake->incoming_head == fake->incoming_count
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    check(0, "32-bit MMIO offset");
    return 0;
}

static uint64_t fake_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fake_mailbox *fake = opaque;
    struct ntasi_asc_message *message;

    check(fake->incoming_head < fake->incoming_count, "incoming message exists");
    message = &fake->incoming[fake->incoming_head];
    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return message->payload;
    check(offset == NTASI_ASC_MBOX_I2A_RECV1, "receive endpoint offset");
    fake->incoming_head++;
    return message->endpoint;
}

static void fake_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fake_mailbox *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        fake->pending_payload = value;
        return;
    }
    check(offset == NTASI_ASC_MBOX_A2I_SEND1, "send endpoint offset");
    check(fake->outgoing_count < MESSAGE_CAPACITY, "outgoing queue capacity");
    fake->outgoing[fake->outgoing_count++] = (struct ntasi_asc_message){
        .payload = fake->pending_payload,
        .endpoint = (uint32_t)value,
    };
}

static void fake_barrier(void *opaque) { (void)opaque; }
static void fake_service(void *opaque) { (void)opaque; }

static const struct ntasi_asc_ops g_asc_ops = {
    .cpu_read32 = fake_cpu_read32,
    .cpu_write32 = fake_cpu_write32,
    .mailbox_read32 = fake_mailbox_read32,
    .mailbox_read64 = fake_mailbox_read64,
    .mailbox_write64 = fake_mailbox_write64,
    .dma_read_barrier = fake_barrier,
    .dma_write_barrier = fake_barrier,
    .service = fake_service,
};

static int fake_allocate(void *opaque, uint8_t endpoint, size_t size,
                         struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fake_mailbox *fake = opaque;
    unsigned int index;

    check(size == SHARED_BYTES, "one-page RTKit system buffer requested");
    if (endpoint == NTASI_RTKIT_EP_CRASHLOG)
        index = 0;
    else if (endpoint == NTASI_RTKIT_EP_SYSLOG)
        index = 1;
    else if (endpoint == NTASI_RTKIT_EP_IOREPORT)
        index = 2;
    else
        index = 3;
    *buffer = (struct ntasi_rtkit_shared_buffer){
        .cpu_address = fake->shared[index],
        .device_address = UINT64_C(0x4000) + index * SHARED_BYTES,
        .size = sizeof(fake->shared[index]),
    };
    return 0;
}

static void fake_release(void *opaque, uint8_t endpoint,
                         struct ntasi_rtkit_shared_buffer *buffer)
{
    (void)opaque;
    (void)endpoint;
    (void)buffer;
}

static void fake_crashed(void *opaque,
                         const struct ntasi_rtkit_shared_buffer *crashlog)
{
    (void)opaque;
    (void)crashlog;
}

static const struct ntasi_rtkit_runtime_ops g_runtime_ops = {
    .allocate_shared = fake_allocate,
    .release_shared = fake_release,
    .crashed = fake_crashed,
};

static uint64_t typed(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static void prepare_boot(struct fake_mailbox *fake)
{
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) | NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;
    uint32_t endpoints = UINT32_C(1) << NTASI_RTKIT_EP_MGMT |
                         UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_SYSLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_OSLOG;

    enqueue(fake, NTASI_RTKIT_EP_MGMT, hello);
    /* Base 0 advertises the system endpoints; dcpep lives at 0x37, which is
     * bit 23 of the base-1 word (0x37 - 0x20). Without that second EPMAP the
     * runtime refuses to send to endpoint 0x37 at all. */
    enqueue(fake, NTASI_RTKIT_EP_MGMT, typed(NTASI_RTKIT_MGMT_EPMAP) | endpoints);
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            typed(NTASI_RTKIT_MGMT_EPMAP) |
                (UINT64_C(1) << (ASI_DCPEP_ENDPOINT - 0x20u)) |
                ((uint64_t)1 << NTASI_RTKIT_EPMAP_BASE_SHIFT) |
                NTASI_RTKIT_EPMAP_DONE);
    enqueue(fake, NTASI_RTKIT_EP_CRASHLOG, typed(1) | (UINT64_C(1) << 44));
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            typed(7) | (uint64_t)NTASI_RTKIT_POWER_ON);
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            typed(0x0b) | (uint64_t)NTASI_RTKIT_POWER_ON);
}

/* ---- Callback observer ---- */

struct observer {
    unsigned int calls;
    char tag[4];
    uint32_t swap_id;
    uint32_t in_len;
    int decline;
    uint8_t saw_zeroed_reply;
    struct fake_mailbox *fake;
    uint64_t now_us;
    uint32_t pump_count;
    uint32_t init_after_pumps;
};

static int observe(void *opaque, const char tag[4], const uint8_t *input,
                   uint32_t input_len, uint8_t *output, uint32_t output_len)
{
    struct observer *o = opaque;

    o->calls++;
    memcpy(o->tag, tag, 4);
    o->in_len = input_len;
    if (memcmp(tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 0) {
        struct asi_dcpep_swap_complete sc;

        check(asi_dcpep_swap_complete_parse(input, input_len, &sc) ==
                  ASI_DCPEP_OK,
              "observer parses D589");
        o->swap_id = sc.swap_id;
    }
    if (output != NULL && output_len != 0) {
        uint32_t i;

        o->saw_zeroed_reply = 1;
        for (i = 0; i < output_len; i++) {
            if (output[i] != 0)
                o->saw_zeroed_reply = 0;
        }
    }
    return o->decline;
}

/* ---- Fixture ---- */

struct fixture {
    struct fake_mailbox fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct asi_dcp_dcpep_runtime dcpep;
    struct observer observer;
    uint8_t *shmem;
    unsigned int outgoing_after_boot;
};

static int fixture_pump(void *opaque)
{
    struct observer *observer = opaque;

    observer->now_us += ASI_DCP_DCPEP_WAIT_INTERVAL_US;
    observer->pump_count++;
    if (observer->init_after_pumps != 0 &&
        observer->pump_count == observer->init_after_pumps) {
        enqueue(observer->fake, ASI_DCPEP_ENDPOINT,
                asi_dcpep_msg_init_complete());
    }
    return 0;
}

static uint64_t fixture_now_us(void *opaque)
{
    struct observer *observer = opaque;

    return observer->now_us;
}

static void fixture_prepare(struct fixture *f, int install_callback)
{
    struct asi_dcp_dcpep_runtime_ops ops;

    memset(f, 0, sizeof(*f));
    f->shmem = calloc(1, ASI_DCPEP_SHMEM_SIZE);
    check(f->shmem != NULL, "shmem allocated");

    memset(&ops, 0, sizeof(ops));
    ops.pump = fixture_pump;
    ops.callback = install_callback ? observe : NULL;
    ops.now_us = fixture_now_us;
    f->observer.fake = &f->fake;

    prepare_boot(&f->fake);
    check(ntasi_asc_init(&f->asc, &g_asc_ops, &f->fake, 64) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&f->rtkit, &f->asc, &g_runtime_ops, &f->fake,
                                   256) == 0,
          "RTKit runtime init");
    check(ntasi_rtkit_runtime_boot(&f->rtkit) == 0, "RTKit boot");
    f->outgoing_after_boot = f->fake.outgoing_count;

    check(asi_dcp_dcpep_runtime_init(&f->dcpep, &f->rtkit, f->shmem,
                                     ASI_DCPEP_SHMEM_SIZE, UINT64_C(0x8000000),
                                     &ops, &f->observer) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dcpep runtime init");
}

static void fixture_start(struct fixture *f, int install_callback)
{
    fixture_prepare(f, install_callback);

    enqueue(&f->fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());
    check(asi_dcp_dcpep_runtime_initialize(&f->dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dcpep SetShmem/InitComplete handshake");
    check(f->dcpep.initialized == 1, "dcpep initialized");
}

static void fixture_stop(struct fixture *f)
{
    asi_dcp_dcpep_runtime_stop(&f->dcpep);
    free(f->shmem);
    f->shmem = NULL;
}

/* Write a DCP->AP callback into a channel and return the Msg word that
 * announces it. */
static uint64_t place_callback(struct fixture *f, uint8_t ctx,
                               uint32_t channel_base, uint32_t off,
                               const char tag[4], const uint8_t *payload,
                               uint32_t in_len, uint32_t out_len)
{
    uint8_t hdr[ASI_DCPEP_CALL_HDR_SIZE];

    check(asi_dcpep_call_hdr_pack(tag, in_len, out_len, hdr) == ASI_DCPEP_OK,
          "place_callback: header");
    memcpy(f->shmem + channel_base + off, hdr, sizeof(hdr));
    if (in_len != 0 && payload != NULL) {
        memcpy(f->shmem + channel_base + off + ASI_DCPEP_CALL_HDR_SIZE, payload,
               in_len);
    }
    /* Dirty the reply region so the runtime's zero-fill is observable. */
    memset(f->shmem + channel_base + off + ASI_DCPEP_CALL_HDR_SIZE + in_len,
           0xA5, out_len);
    return asi_dcpep_msg(ctx, false, (uint16_t)off,
                         asi_dcpep_call_data_size(in_len, out_len));
}

/* ---- Tests ---- */

/*
 * The headline case: a D589 swap-complete lands on the CB channel while an
 * A408 call is still waiting for its ACK. The call must still complete, the
 * callback must be delivered with its swap_id intact, and DCP must be
 * acknowledged on the context the callback arrived on.
 */
static void test_swap_complete_interleaved_with_call(void)
{
    struct fixture f;
    uint8_t payload[ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE];
    uint8_t response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];
    uint8_t request[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE];
    uint64_t cb_message;
    unsigned int base;

    fixture_start(&f, 1);
    memset(request, 0, sizeof(request));
    memset(payload, 0, sizeof(payload));
    payload[0] = 0x2A; /* swap_id = 42, LE u32 at offset 0 */

    cb_message = place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                                0x80, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, payload,
                                sizeof(payload), 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, cb_message);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A408", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "A408 completes despite an interleaved DCP callback");

    check(f.observer.calls == 1, "callback delivered exactly once");
    check(memcmp(f.observer.tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 0,
          "callback tag is D589");
    check(f.observer.swap_id == 42u, "D589 swap_id decoded from shared memory");
    check(f.observer.in_len == ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE,
          "callback input length is the header's in_len");
    check(f.dcpep.callbacks_seen == 1 && f.dcpep.callbacks_declined == 0,
          "handled callback is counted, not declined");

    /* Outgoing during the call: the A408 Msg, then the callback ACK. */
    check(f.fake.outgoing_count == base + 2, "call emits two mailbox messages");
    check(f.fake.outgoing[base].endpoint == ASI_DCPEP_ENDPOINT,
          "A408 goes to endpoint 0x37");
    check(f.fake.outgoing[base + 1].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "callback acknowledged with dcpep_msg(CB,0,0)|ACK");
    fixture_stop(&f);
}

/*
 * A callback whose tag this driver does not model is still acknowledged, with
 * its reply region zeroed. Asahi drops such a callback without acknowledging
 * (iomfb.c:271-274), which a bounded synchronous caller cannot survive: the
 * outstanding call would simply time out. The decline is counted so the
 * divergence stays visible.
 */
static void test_unmodelled_callback_is_still_acknowledged(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};
    unsigned int base;

    fixture_start(&f, 1);
    f.observer.decline = -1;

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE, 0,
                           "D111", NULL, 0, 8));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "call survives an unmodelled callback");
    check(f.dcpep.callbacks_declined == 1, "declined callback counted");
    check(memcmp(f.dcpep.last_declined_tag, "D111", 4) == 0,
          "first declined tag recorded");
    check(f.observer.saw_zeroed_reply == 1,
          "reply region is zeroed before the handler runs (Asahi iomfb.c:281-283)");
    check(f.fake.outgoing[base + 1].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "unmodelled callback is acknowledged anyway");
    fixture_stop(&f);
}

/* With no handler installed at all, the runtime must still keep DCP moving. */
static void test_no_handler_still_acknowledges(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};

    fixture_start(&f, 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE, 0,
                           ASI_DCPEP_CB_SWAP_ABORT_TAG, NULL, 0, 0));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "call survives a callback with no handler installed");
    check(f.dcpep.callbacks_seen == 1 && f.dcpep.callbacks_declined == 1,
          "callback counted as seen and declined");
    fixture_stop(&f);
}

/*
 * The OOBCMD/OOBCB wrinkle end to end: a callback announced with CTX==OOBCMD
 * is read from the OOBCB buffer and acknowledged back on OOBCMD.
 */
static void test_oob_callback_routing(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};
    uint8_t payload[ASI_DCPEP_SWAP_ABORT_INPUT_SIZE] = {0x07, 0, 0, 0};
    unsigned int base;

    fixture_start(&f, 1);
    /* Deliberately poison the OOBCMD buffer at the same offset: if the
     * runtime read from OOBCMD instead of OOBCB it would see this tag. */
    check(asi_dcpep_call_hdr_pack("DBAD", 0, 0,
                                  f.shmem + ASI_DCPEP_CH_OOBCMD_BASE) ==
              ASI_DCPEP_OK,
          "poison OOBCMD buffer");

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_OOBCMD, ASI_DCPEP_CH_OOBCB_BASE, 0,
                           ASI_DCPEP_CB_SWAP_ABORT_TAG, payload,
                           sizeof(payload), 0));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "call survives an OOB callback");
    check(memcmp(f.observer.tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 0,
          "OOBCMD callback was read from the OOBCB buffer");
    check(f.fake.outgoing[base + 1].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_OOBCMD, true, 0, 0),
          "OOB callback acknowledged on OOBCMD, the context it arrived on");
    fixture_stop(&f);
}

/* A callback arriving before InitComplete must not abort the handshake. */
static void test_callback_before_init_complete(void)
{
    struct fake_mailbox fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct asi_dcp_dcpep_runtime dcpep;
    struct observer observer;
    struct asi_dcp_dcpep_runtime_ops ops;
    uint8_t *shmem = calloc(1, ASI_DCPEP_SHMEM_SIZE);
    uint8_t hdr[ASI_DCPEP_CALL_HDR_SIZE];

    check(shmem != NULL, "shmem allocated");
    memset(&fake, 0, sizeof(fake));
    memset(&observer, 0, sizeof(observer));
    memset(&ops, 0, sizeof(ops));
    ops.pump = fixture_pump;
    ops.callback = observe;
    ops.now_us = fixture_now_us;
    observer.fake = &fake;

    prepare_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 64) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&rtkit, &asc, &g_runtime_ops, &fake, 256) == 0,
          "RTKit runtime init");
    check(ntasi_rtkit_runtime_boot(&rtkit) == 0, "RTKit boot");
    check(asi_dcp_dcpep_runtime_init(&dcpep, &rtkit, shmem, ASI_DCPEP_SHMEM_SIZE,
                                     UINT64_C(0x8000000), &ops, &observer) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dcpep runtime init");

    /* initialize() zeroes the shared region before sending SetShmem, so the
     * callback bytes have to be staged by the enqueue order, not written
     * ahead of time: place a header that survives the zero-fill by writing it
     * after init but before the handshake messages are drained. Simplest
     * faithful arrangement: an all-zero header is tag "\0\0\0\0" with
     * in_len/out_len 0, which is a legal frame the observer will decline. */
    memset(hdr, 0, sizeof(hdr));
    enqueue(&fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, 0, ASI_DCPEP_CALL_HDR_SIZE));
    enqueue(&fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());
    observer.decline = -1;

    check(asi_dcp_dcpep_runtime_initialize(&dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "InitComplete still observed after an early callback");
    check(dcpep.initialized == 1, "runtime initialized");
    check(dcpep.callbacks_seen == 1, "early callback serviced");

    asi_dcp_dcpep_runtime_stop(&dcpep);
    free(shmem);
}

/* START_ENDPOINT is fire-and-forget.  A healthy DCP that publishes
 * InitComplete after 410 ms and 4100 empty polls must survive.  This is both
 * later than the former ~4 ms Windows budget and beyond its hard 4096-poll
 * cap, so restoring either old condition makes the test fail. */
static void test_delayed_init_complete_uses_elapsed_deadline(void)
{
    struct fixture f;

    fixture_prepare(&f, 0);
    f.observer.init_after_pumps = 4100u;

    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "InitComplete later than the old four-millisecond budget succeeds");
    check(f.dcpep.initialized == 1, "delayed InitComplete initializes runtime");
    check(f.dcpep.init_elapsed_us == 410000u &&
              f.dcpep.init_elapsed_us > 4096u,
          "initialization is governed by measured elapsed time");
    check(f.observer.pump_count == 4100u,
          "fake endpoint became ready after 4100 bounded waits");
    fixture_stop(&f);
}

/* The larger readiness window must remain a hard bound.  Fake monotonic time
 * makes this deterministic and fast under both native and sanitizers. */
static void test_init_complete_timeout_is_bounded(void)
{
    struct fixture f;

    fixture_prepare(&f, 0);
    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "missing InitComplete reaches the elapsed-time deadline");
    check(f.dcpep.initialized == 0, "timeout does not publish initialized");
    check(f.dcpep.init_elapsed_us == ASI_DCP_DCPEP_INIT_TIMEOUT_US,
          "timeout records the exact 500-ms budget");
    check(f.observer.pump_count ==
              ASI_DCP_DCPEP_INIT_TIMEOUT_US /
                  ASI_DCP_DCPEP_WAIT_INTERVAL_US,
          "timeout performs only the bounded number of waits");
    fixture_stop(&f);
}

/* A malformed callback frame is a protocol error, not something to ack. */
static void test_malformed_callback_fails_the_call(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};

    fixture_start(&f, 1);
    /* LEN shorter than the mandatory 12-byte header. */
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, 0, 4));
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_RANGE,
          "a truncated callback frame fails the call rather than being acked");
    check(f.dcpep.call_pending == 0, "failed call clears the pending flag");
    fixture_stop(&f);
}

/*
 * Governing rule, second instance: a message from an endpoint this runtime
 * does not model must not fail the outstanding call. Before the rule was
 * written down this was ERR_PROTOCOL -- the same allowlist-by-assumption
 * shape as the interleaved-callback bug, just on a different axis.
 */
static void test_foreign_endpoint_is_ignored_not_fatal(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};

    fixture_start(&f, 1);
    /* Endpoint 0x2a (dptx-port) is a real DCP endpoint this runtime does not
     * consume; the fixture installs no other_application handler. */
    enqueue(&f.fake, 0x2a, UINT64_C(0xDEADBEEF));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "a foreign endpoint's message does not fail the dcpep call");
    check(f.dcpep.foreign_messages == 1, "foreign message counted");
    check(f.dcpep.first_foreign_endpoint == 0x2a,
          "first foreign endpoint recorded");
    fixture_stop(&f);
}

int main(void)
{
    test_delayed_init_complete_uses_elapsed_deadline();
    test_init_complete_timeout_is_bounded();
    test_swap_complete_interleaved_with_call();
    test_foreign_endpoint_is_ignored_not_fatal();
    test_unmodelled_callback_is_still_acknowledged();
    test_no_handler_still_acknowledges();
    test_oob_callback_routing();
    test_callback_before_init_complete();
    test_malformed_callback_fails_the_call();

    printf("apple-dcp-dcpep-runtime: interleaved callback dispatch passed\n");
    return 0;
}
