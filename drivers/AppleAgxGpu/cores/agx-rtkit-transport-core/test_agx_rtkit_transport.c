/* SPDX-License-Identifier: MIT */
#include "agx_rtkit_transport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#define TEST_ALIGN __declspec(align(NTASI_AGX_RTKIT_UAT_PAGE_SIZE))
#else
#define TEST_ALIGN __attribute__((aligned(NTASI_AGX_RTKIT_UAT_PAGE_SIZE)))
#endif

#define TEST_DVA (NTASI_AGX_RTKIT_DVA_BASE + UINT64_C(0x4000))

static TEST_ALIGN uint8_t shared[NTASI_AGX_RTKIT_UAT_PAGE_SIZE];
static uint64_t physical_pages[1];

struct fake_platform {
    struct ntasi_asc_message incoming[8];
    size_t incoming_count;
    size_t incoming_head;
    struct ntasi_asc_message outgoing[8];
    size_t outgoing_count;
    uint64_t pending_payload;
    unsigned allocations;
    unsigned releases;
    unsigned maps;
    unsigned unmaps;
    int fail_allocate;
    int fail_map;
    int fail_unmap;
    int bad_physical_page;
    int bad_device_address;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-rtkit-transport: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t cpu_read32(void *opaque, uint32_t offset)
{
    (void)opaque;
    (void)offset;
    return 0;
}

static void cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    (void)opaque;
    (void)offset;
    (void)value;
}

static uint32_t mailbox_read32(void *opaque, uint32_t offset)
{
    struct fake_platform *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_CONTROL)
        return 0;
    check(offset == NTASI_ASC_MBOX_I2A_CONTROL,
          "mailbox control offset");
    return fake->incoming_head == fake->incoming_count
               ? NTASI_ASC_MBOX_CONTROL_EMPTY
               : 0;
}

static uint64_t mailbox_read64(void *opaque, uint32_t offset)
{
    struct fake_platform *fake = opaque;
    struct ntasi_asc_message *message =
        &fake->incoming[fake->incoming_head];

    check(fake->incoming_head < fake->incoming_count,
          "inbound message available");
    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return message->payload;
    check(offset == NTASI_ASC_MBOX_I2A_RECV1,
          "mailbox receive endpoint offset");
    fake->incoming_head++;
    return message->endpoint;
}

static void mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fake_platform *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        fake->pending_payload = value;
        return;
    }
    check(offset == NTASI_ASC_MBOX_A2I_SEND1,
          "mailbox send endpoint offset");
    check(fake->outgoing_count <
              sizeof(fake->outgoing) / sizeof(fake->outgoing[0]),
          "outbound mailbox capacity");
    fake->outgoing[fake->outgoing_count].payload = fake->pending_payload;
    fake->outgoing[fake->outgoing_count].endpoint = (uint32_t)value;
    fake->outgoing_count++;
}

static void barrier(void *opaque)
{
    (void)opaque;
}

static const struct ntasi_asc_ops asc_ops = {
    .cpu_read32 = cpu_read32,
    .cpu_write32 = cpu_write32,
    .mailbox_read32 = mailbox_read32,
    .mailbox_read64 = mailbox_read64,
    .mailbox_write64 = mailbox_write64,
    .dma_read_barrier = barrier,
    .dma_write_barrier = barrier,
};

static int allocate_pages(
    void *opaque, uint8_t endpoint, size_t size, size_t alignment,
    struct ntasi_agx_rtkit_page_allocation *allocation)
{
    struct fake_platform *fake = opaque;

    check(endpoint == NTASI_RTKIT_EP_CRASHLOG,
          "crashlog owns test allocation");
    check(size == NTASI_AGX_RTKIT_UAT_PAGE_SIZE &&
              alignment == NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
          "4K request rounds to one 16K UAT page");
    if (fake->fail_allocate)
        return -1;
    physical_pages[0] = fake->bad_physical_page
                            ? UINT64_C(0x200001000)
                            : UINT64_C(0x200000000);
    allocation->cpu_address = shared;
    allocation->size = sizeof(shared);
    allocation->physical_pages = physical_pages;
    allocation->page_count = 1;
    allocation->cookie = fake;
    fake->allocations++;
    return 0;
}

static void release_pages(
    void *opaque, uint8_t endpoint,
    struct ntasi_agx_rtkit_page_allocation *allocation)
{
    struct fake_platform *fake = opaque;

    check(endpoint == NTASI_RTKIT_EP_CRASHLOG &&
              allocation->cpu_address == shared,
          "release preserves allocation identity");
    fake->releases++;
}

static int map_pages(void *opaque, uint8_t endpoint,
                     const uint64_t *pages, size_t page_count,
                     size_t size, uint64_t *device_address)
{
    struct fake_platform *fake = opaque;

    check(endpoint == NTASI_RTKIT_EP_CRASHLOG &&
              pages == physical_pages && page_count == 1 &&
              size == NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
          "map receives verified UAT-page vector");
    if (fake->fail_map)
        return -1;
    *device_address = fake->bad_device_address
                          ? TEST_DVA + UINT64_C(0x1000)
                          : TEST_DVA;
    fake->maps++;
    return 0;
}

static int unmap_pages(void *opaque, uint8_t endpoint,
                       uint64_t device_address, size_t size)
{
    struct fake_platform *fake = opaque;

    check(endpoint == NTASI_RTKIT_EP_CRASHLOG &&
              size == NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
          "unmap preserves endpoint and size");
    check(device_address == TEST_DVA ||
              device_address == TEST_DVA + UINT64_C(0x1000),
          "unmap preserves returned DVA");
    fake->unmaps++;
    return fake->fail_unmap ? -1 : 0;
}

static const struct ntasi_agx_rtkit_transport_ops transport_ops = {
    allocate_pages,
    release_pages,
    map_pages,
    unmap_pages,
    NULL,
};

static void initialize(struct fake_platform *fake,
                       struct ntasi_asc_transport *asc,
                       struct ntasi_agx_rtkit_transport *transport)
{
    memset(fake, 0, sizeof(*fake));
    memset(shared, 0, sizeof(shared));
    check(ntasi_asc_init(asc, &asc_ops, fake, 8) == NTASI_ASC_OK,
          "initialize ASC transport");
    check(ntasi_agx_rtkit_transport_init(
              transport, asc, &transport_ops, fake, 16) ==
              NTASI_AGX_RTKIT_TRANSPORT_OK,
          "initialize AGX RTKit/UAT composition");
}

static void enqueue_crashlog_request(struct fake_platform *fake)
{
    fake->incoming[0].endpoint = NTASI_RTKIT_EP_CRASHLOG;
    fake->incoming[0].payload =
        ntasi_rtkit_with_mgmt_type(0, 1) | (UINT64_C(1) << 44);
    fake->incoming_count = 1;
}

static void test_mapping_and_firmware_ownership(void)
{
    struct fake_platform fake;
    struct ntasi_asc_transport asc;
    struct ntasi_agx_rtkit_transport transport;

    initialize(&fake, &asc, &transport);
    enqueue_crashlog_request(&fake);
    check(ntasi_agx_rtkit_transport_service(&transport, NULL) ==
              NTASI_RTKIT_RUNTIME_OK,
          "service mapped crashlog request");
    check(fake.allocations == 1 && fake.maps == 1 &&
              fake.outgoing_count == 1 &&
              transport.buffers[0].mapped_length ==
                  NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
          "one rounded allocation is mapped and acknowledged");
    check(fake.outgoing[0].endpoint == NTASI_RTKIT_EP_CRASHLOG &&
              (fake.outgoing[0].payload &
               NTASI_AGX_RTKIT_MESSAGE_DVA_MASK) ==
                  (TEST_DVA & NTASI_AGX_RTKIT_MESSAGE_DVA_MASK),
          "reply carries canonical UAT DVA low field");
    check(ntasi_agx_rtkit_transport_release(&transport) ==
              NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE &&
              fake.unmaps == 0 && fake.releases == 0,
          "live firmware ownership pins mapping and pages");
    check(ntasi_agx_rtkit_transport_mark_firmware_quiesced(&transport) ==
              NTASI_AGX_RTKIT_TRANSPORT_OK &&
              ntasi_agx_rtkit_transport_release(&transport) ==
                  NTASI_AGX_RTKIT_TRANSPORT_OK,
          "proven quiesce permits unmap and release");
    check(fake.unmaps == 1 && fake.releases == 1 &&
              transport.buffers[0].allocation_active == 0,
          "mapping and backing release exactly once");
}

static void test_unmap_failure_retains_pages(void)
{
    struct fake_platform fake;
    struct ntasi_asc_transport asc;
    struct ntasi_agx_rtkit_transport transport;

    initialize(&fake, &asc, &transport);
    enqueue_crashlog_request(&fake);
    check(ntasi_agx_rtkit_transport_service(&transport, NULL) == 0,
          "map before unmap failure");
    (void)ntasi_agx_rtkit_transport_mark_firmware_quiesced(&transport);
    fake.fail_unmap = 1;
    check(ntasi_agx_rtkit_transport_release(&transport) ==
              NTASI_AGX_RTKIT_TRANSPORT_ERR_RELEASE &&
              transport.buffers[0].release_pending != 0 &&
              fake.releases == 0,
          "failed UAT unmap retains physical backing");
    fake.fail_unmap = 0;
    check(ntasi_agx_rtkit_transport_retry_release(&transport) ==
              NTASI_AGX_RTKIT_TRANSPORT_OK &&
              fake.unmaps == 2 && fake.releases == 1,
          "retry releases retained mapping and pages");
}

static void test_fail_closed_allocation_paths(void)
{
    struct fake_platform fake;
    struct ntasi_asc_transport asc;
    struct ntasi_agx_rtkit_transport transport;

    initialize(&fake, &asc, &transport);
    enqueue_crashlog_request(&fake);
    fake.fail_allocate = 1;
    check(ntasi_agx_rtkit_transport_service(&transport, NULL) ==
              NTASI_RTKIT_RUNTIME_ERR_BUFFER &&
              fake.maps == 0 && fake.releases == 0,
          "allocation failure creates no ownership");

    initialize(&fake, &asc, &transport);
    enqueue_crashlog_request(&fake);
    fake.bad_physical_page = 1;
    check(ntasi_agx_rtkit_transport_service(&transport, NULL) ==
              NTASI_RTKIT_RUNTIME_ERR_BUFFER &&
              fake.maps == 0 && fake.releases == 1,
          "misaligned physical page is rejected and released");

    initialize(&fake, &asc, &transport);
    enqueue_crashlog_request(&fake);
    fake.fail_map = 1;
    check(ntasi_agx_rtkit_transport_service(&transport, NULL) ==
              NTASI_RTKIT_RUNTIME_ERR_BUFFER &&
              fake.maps == 0 && fake.releases == 1,
          "transactional map failure releases backing");

    initialize(&fake, &asc, &transport);
    enqueue_crashlog_request(&fake);
    fake.bad_device_address = 1;
    check(ntasi_agx_rtkit_transport_service(&transport, NULL) ==
              NTASI_RTKIT_RUNTIME_ERR_BUFFER &&
              fake.maps == 1 && fake.unmaps == 1 && fake.releases == 1,
          "invalid DVA is unpublished before backing release");
}

static void test_application_send_state(void)
{
    struct fake_platform fake;
    struct ntasi_asc_transport asc;
    struct ntasi_agx_rtkit_transport transport;

    initialize(&fake, &asc, &transport);
    check(ntasi_agx_rtkit_transport_send(
              &transport, 0x20, UINT64_C(0x81)) ==
              NTASI_RTKIT_RUNTIME_ERR_STATE,
          "application send rejects an unbooted RTKit transport");
    transport.rtkit.booted = true;
    transport.rtkit.iop_power = NTASI_RTKIT_POWER_ON;
    transport.rtkit.ap_power = NTASI_RTKIT_POWER_ON;
    transport.rtkit.advertised_endpoints[0x20u / 32u] |= 1u << (0x20u % 32u);
    check(ntasi_agx_rtkit_transport_send(
              &transport, 0x20, UINT64_C(0x00810fa000000000)) ==
              NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 1 &&
              fake.outgoing[0].endpoint == 0x20 &&
              fake.outgoing[0].payload == UINT64_C(0x00810fa000000000),
          "booted transport publishes an exact application payload");
    check(ntasi_agx_rtkit_transport_send(&transport, 0x1f, 0) ==
              NTASI_RTKIT_RUNTIME_ERR_ARGUMENT &&
              ntasi_agx_rtkit_transport_send(NULL, 0x20, 0) ==
                  NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT,
          "transport application send validates endpoint and owner");
}

static void test_dva_allocator(void)
{
    struct ntasi_agx_rtkit_dva_allocator allocator;
    uint64_t addresses[NTASI_AGX_RTKIT_BUFFER_COUNT];
    uint64_t reused = 0;

    ntasi_agx_rtkit_dva_allocator_init(&allocator);
    allocator.mappings[0].address = NTASI_AGX_RTKIT_DVA_BASE;
    allocator.mappings[0].size =
        (size_t)(NTASI_AGX_RTKIT_DVA_LIMIT - NTASI_AGX_RTKIT_DVA_BASE) +
        NTASI_AGX_RTKIT_UAT_PAGE_SIZE;
    allocator.mappings[0].active = 1;
    check(ntasi_agx_rtkit_dva_reserve(
              &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
              &reused) == NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE,
          "corrupt live DVA mapping is rejected before end arithmetic");
    ntasi_agx_rtkit_dva_allocator_init(&allocator);
    check(ntasi_agx_rtkit_dva_reserve(
              &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
              &addresses[0]) == NTASI_AGX_RTKIT_TRANSPORT_OK &&
              addresses[0] == NTASI_AGX_RTKIT_DVA_BASE,
          "DVA allocation starts at canonical RTKit base");
    check(ntasi_agx_rtkit_dva_reserve(
              &allocator, 2u * NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
              &addresses[1]) == NTASI_AGX_RTKIT_TRANSPORT_OK &&
              addresses[1] == addresses[0] +
                                  NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
          "DVA allocation packs mixed-size mappings without overlap");
    check(ntasi_agx_rtkit_dva_reserve(
              &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
              &addresses[2]) == NTASI_AGX_RTKIT_TRANSPORT_OK &&
              ntasi_agx_rtkit_dva_reserve(
                  &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE,
                  &addresses[3]) == NTASI_AGX_RTKIT_TRANSPORT_OK,
          "all four RTKit endpoint slots allocate");
    check(ntasi_agx_rtkit_dva_reserve(
              &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE, &reused) ==
              NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE,
          "fifth live RTKit mapping is rejected");
    check(ntasi_agx_rtkit_dva_release(
              &allocator, addresses[1],
              2u * NTASI_AGX_RTKIT_UAT_PAGE_SIZE) ==
              NTASI_AGX_RTKIT_TRANSPORT_OK &&
              ntasi_agx_rtkit_dva_reserve(
                  &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE, &reused) ==
                  NTASI_AGX_RTKIT_TRANSPORT_OK &&
              reused == addresses[1],
          "released DVA hole is reused first-fit");
    check(ntasi_agx_rtkit_dva_release(
              &allocator, addresses[1],
              2u * NTASI_AGX_RTKIT_UAT_PAGE_SIZE) ==
              NTASI_AGX_RTKIT_TRANSPORT_ERR_NOT_FOUND,
          "DVA release requires exact active address and size");
    check(ntasi_agx_rtkit_dva_reserve(
              &allocator, NTASI_AGX_RTKIT_UAT_PAGE_SIZE - 1u, &reused) ==
              NTASI_AGX_RTKIT_TRANSPORT_ERR_ARGUMENT,
          "misaligned DVA size is rejected");
}

int main(void)
{
    test_dva_allocator();
    test_mapping_and_firmware_ownership();
    test_unmap_failure_retains_pages();
    test_fail_closed_allocation_paths();
    test_application_send_state();
    puts("agx-rtkit-transport: UAT buffer ownership contract passed");
    return 0;
}
