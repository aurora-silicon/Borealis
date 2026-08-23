/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_uat_backend.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-uat-backend: FAIL: %s\n", what);
        exit(1);
    }
}

struct fake_platform {
    uint32_t events[512];
    uint32_t event_count;
    uint32_t fail_allocate_id;
    uint32_t fail_publish_id;
    uint32_t fail_unpublish_id;
    uint32_t invalid_root_id;
    uint32_t live_pages;
    uint64_t last_ttbr0;
    uint64_t last_ttbr1;
};

static int32_t fake_allocate(void *context, uint32_t vm_id, uint32_t level,
                             struct agxw_uat_page *out_page)
{
    struct fake_platform *platform = (struct fake_platform *)context;

    check(level == 1u, "allocator is asked for an L1 root");
    check(out_page != NULL, "allocator receives an output page");
    platform->events[platform->event_count++] = 1000u + vm_id;
    if (platform->fail_allocate_id == vm_id) {
        return -1001;
    }
    out_page->physical_address =
        UINT64_C(0x10000000) + (uint64_t)vm_id * NTASI_AGX_UAT_PAGE_SIZE;
    out_page->cpu_cookie = UINT64_C(0x20000000) + vm_id;
    out_page->platform_cookie = UINT64_C(0x30000000) + vm_id;
    if (platform->invalid_root_id == vm_id) {
        out_page->physical_address++;
    }
    platform->live_pages++;
    return 0;
}

static void fake_free(void *context, uint32_t vm_id,
                      const struct agxw_uat_page *page)
{
    struct fake_platform *platform = (struct fake_platform *)context;

    check(page != NULL && page->cpu_cookie != 0u,
          "free receives the allocated root");
    check(platform->live_pages != 0u, "free cannot underflow live roots");
    platform->events[platform->event_count++] = 5000u + vm_id;
    platform->live_pages--;
}

static int32_t fake_publish(void *context, uint32_t vm_id,
                            uint64_t ttbr0, uint64_t ttbr1)
{
    struct fake_platform *platform = (struct fake_platform *)context;

    platform->events[platform->event_count++] = 2000u + vm_id;
    platform->last_ttbr0 = ttbr0;
    platform->last_ttbr1 = ttbr1;
    if (platform->fail_publish_id == vm_id) {
        return -1002;
    }
    return 0;
}

static int32_t fake_unpublish(void *context, uint32_t vm_id)
{
    struct fake_platform *platform = (struct fake_platform *)context;

    platform->events[platform->event_count++] = 4000u + vm_id;
    if (platform->fail_unpublish_id == vm_id) {
        return -1003;
    }
    return 0;
}

static void fake_tlbi(void *context, uint32_t vm_id)
{
    struct fake_platform *platform = (struct fake_platform *)context;

    platform->events[platform->event_count++] = 3000u + vm_id;
}

static void init_backend(struct agxw_uat_backend *backend,
                         struct fake_platform *platform,
                         struct agxw_uat_platform_ops *ops)
{
    memset(platform, 0, sizeof(*platform));
    memset(ops, 0, sizeof(*ops));
    ops->context = platform;
    ops->allocate_root = fake_allocate;
    ops->free_root = fake_free;
    ops->publish = fake_publish;
    ops->unpublish = fake_unpublish;
    ops->tlbi_asid = fake_tlbi;
    agxw_uat_backend_init(backend, ops);
}

static void test_configuration_and_preflight(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct fake_platform platform;
    int32_t platform_status;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_context_create(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_NOT_CONFIGURED,
          "user context refuses to exist before kernel TTBR1");
    check(platform.event_count == 0u,
          "unconfigured context never allocates or publishes");
    check(agxw_uat_backend_configure_kernel_root(&backend, 0u) ==
              AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "physical address zero is not a kernel root");
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x4001u) ==
              AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "misaligned kernel root rejected");
    check(agxw_uat_backend_configure_kernel_root(
              &backend, UINT64_C(1) << 48) == AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "kernel root outside TTBR field rejected");
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK,
          "aligned inherited kernel TTBR1 configures");

    ops.publish = NULL;
    agxw_uat_backend_init(&backend, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE,
          "incomplete publication platform fails preflight");
    check(platform.event_count == 0u,
          "platform preflight is inert");
}

static void test_create_publish_destroy_order(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct agxw_uat_context context;
    struct fake_platform platform;
    uint64_t pa;
    uint16_t asid;
    int32_t platform_status;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK,
          "create test configures kernel root");
    check(agxw_uat_backend_context_create(&backend, 7u, &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "context creates");
    check(platform_status == 0 && backend.live_count == 1u &&
              platform.live_pages == 1u,
          "successful context owns one physical root");
    check(platform.event_count == 3u && platform.events[0] == 1007u &&
              platform.events[1] == 2007u && platform.events[2] == 3007u,
          "create order is allocate, publish, TLBI");
    check(agxw_uat_backend_context_lookup(&backend, 7u, &context) ==
              AGXW_UAT_BACKEND_OK,
          "published context is visible");
    check(context.state == AGXW_UAT_CONTEXT_PUBLISHED && context.vm_id == 7u &&
              context.root.cpu_cookie != 0u && context.root_owned == 1u,
          "context retains its writable root identity");
    check(ntasi_agx_uat_ttbr_decode(context.ttbr0, &pa, &asid) ==
              NTASI_AGX_UAT_OK &&
              pa == context.root.physical_address && asid == 7u,
          "TTBR0 carries allocated root and device ASID");
    check(ntasi_agx_uat_ttbr_decode(context.ttbr1, &pa, &asid) ==
              NTASI_AGX_UAT_OK &&
              pa == 0x8000000u && asid == 7u,
          "TTBR1 inherits kernel root with device ASID");
    check(platform.last_ttbr0 == context.ttbr0 &&
              platform.last_ttbr1 == context.ttbr1,
          "publisher receives exact encoded TTBAT pair");

    check(agxw_uat_backend_unconfigure_kernel_root(&backend) ==
              AGXW_UAT_BACKEND_ERR_BUSY,
          "kernel root cannot disappear under a user ASID");
    check(agxw_uat_backend_context_destroy(&backend, 7u, &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "context destroys");
    check(platform.event_count == 6u && platform.events[3] == 4007u &&
              platform.events[4] == 3007u && platform.events[5] == 5007u,
          "destroy order is unpublish, TLBI, free root");
    check(backend.live_count == 0u && platform.live_pages == 0u,
          "destroy releases physical root and ASID state");
    check(agxw_uat_backend_unconfigure_kernel_root(&backend) ==
              AGXW_UAT_BACKEND_OK,
          "kernel root unconfigures after users are gone");
}

static void test_vidmm_root_rebinding(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct agxw_uat_context context;
    struct fake_platform platform;
    uint64_t physical;
    uint16_t asid;
    int32_t platform_status;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK,
          "root-rebind test configures kernel root");
    check(agxw_uat_backend_context_create(&backend, 9u, &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "root-rebind test creates a temporary root");
    check(platform.live_pages == 1u && platform.event_count == 3u,
          "temporary root is allocated, published and invalidated");

    check(agxw_uat_backend_context_set_root(
              &backend, 9u, 0x4400000u, &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "VidMm root replaces temporary driver root");
    check(platform.event_count == 6u && platform.events[3] == 2009u &&
              platform.events[4] == 3009u && platform.events[5] == 5009u,
          "root rebind order is publish, TLBI, free old root");
    check(platform.live_pages == 0u,
          "driver no longer owns VidMm's root page");
    check(agxw_uat_backend_context_lookup(&backend, 9u, &context) ==
              AGXW_UAT_BACKEND_OK &&
              context.root.physical_address == 0x4400000u &&
              context.root.cpu_cookie == 0u && context.root_owned == 0u,
          "context retains an explicitly external root identity");
    check(ntasi_agx_uat_ttbr_decode(context.ttbr0, &physical, &asid) ==
              NTASI_AGX_UAT_OK && physical == 0x4400000u && asid == 9u,
          "rebound TTBR0 carries VidMm root and original ASID");

    check(agxw_uat_backend_context_set_root(
              &backend, 9u, 0x4400000u, &platform_status) ==
              AGXW_UAT_BACKEND_OK && platform.event_count == 6u,
          "rebinding the same root is an inert success");
    platform.fail_publish_id = 9u;
    check(agxw_uat_backend_context_set_root(
              &backend, 9u, 0x4800000u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_PLATFORM && platform_status == -1002,
          "failed replacement publish preserves platform status");
    check(agxw_uat_backend_context_lookup(&backend, 9u, &context) ==
              AGXW_UAT_BACKEND_OK &&
              context.root.physical_address == 0x4400000u,
          "failed replacement retains the complete old binding");
    platform.fail_publish_id = 0u;

    check(agxw_uat_backend_context_set_root(
              &backend, 9u, 0x4801000u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "misaligned VidMm root is refused");
    check(agxw_uat_backend_context_set_root(
              &backend, 0u, 0x4800000u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "kernel ASID cannot be rebound through the user backend");

    check(agxw_uat_backend_context_destroy(&backend, 9u,
                                           &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "externally rooted context destroys");
    check(platform.live_pages == 0u && platform.events[platform.event_count - 1u] ==
              3009u,
          "destroy invalidates but never frees the external VidMm root");
}

static void test_per_context_root_migration(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct agxw_uat_context first;
    struct agxw_uat_context second;
    struct agxw_uat_context newest;
    struct fake_platform platform;
    const uint64_t root_a = UINT64_C(0x4400000);
    const uint64_t root_b = UINT64_C(0x4800000);
    int32_t platform_status;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_create(
                  &backend, 9u, &platform_status) == AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_create(
                  &backend, 10u, &platform_status) == AGXW_UAT_BACKEND_OK,
          "two contexts exist before root migration");
    check(agxw_uat_backend_context_set_root(
              &backend, 9u, root_a, &platform_status) ==
              AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_set_root(
                  &backend, 10u, root_a, &platform_status) ==
                  AGXW_UAT_BACKEND_OK,
          "both contexts initially adopt root A");

    /* An InitialUpdate publishes desired B in the process layer. Only the
     * targeted idle context is changed by each SetRoot callback. */
    check(agxw_uat_backend_context_set_root(
              &backend, 9u, root_b, &platform_status) ==
              AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_lookup(&backend, 9u, &first) ==
                  AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_lookup(&backend, 10u, &second) ==
                  AGXW_UAT_BACKEND_OK &&
              first.root.physical_address == root_b &&
              second.root.physical_address == root_a,
          "first SetRoot migrates only its targeted context A to B");
    check(agxw_uat_backend_context_set_root(
              &backend, 10u, root_b, &platform_status) ==
              AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_lookup(&backend, 9u, &first) ==
                  AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_lookup(&backend, 10u, &second) ==
                  AGXW_UAT_BACKEND_OK &&
              first.root.physical_address == root_b &&
              second.root.physical_address == root_b,
          "second SetRoot completes migration without regressing first");

    /* A device created while B is desired snapshots B rather than an older
     * context's temporarily retained A root. */
    check(agxw_uat_backend_context_create(
              &backend, 11u, &platform_status) == AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_set_root(
                  &backend, 11u, root_b, &platform_status) ==
                  AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_lookup(&backend, 11u, &newest) ==
                  AGXW_UAT_BACKEND_OK &&
              newest.root.physical_address == root_b,
          "new context during migration adopts latest desired B");

    check(agxw_uat_backend_context_destroy(
              &backend, 11u, &platform_status) == AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_destroy(
                  &backend, 10u, &platform_status) == AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_destroy(
                  &backend, 9u, &platform_status) == AGXW_UAT_BACKEND_OK,
          "migrated contexts destroy independently");
}

static void test_failure_transactions(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct agxw_uat_context context;
    struct fake_platform platform;
    int32_t platform_status;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK,
          "failure test configures kernel root");
    platform.fail_allocate_id = 1u;
    check(agxw_uat_backend_context_create(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_PLATFORM && platform_status == -1001,
          "allocator status is preserved");
    check(backend.live_count == 0u && platform.live_pages == 0u,
          "allocation failure publishes nothing");

    platform.fail_allocate_id = 0u;
    platform.invalid_root_id = 1u;
    check(agxw_uat_backend_context_create(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_ROOT,
          "misaligned platform root rejected");
    check(platform.live_pages == 0u &&
              agxw_uat_backend_context_lookup(&backend, 1u, &context) ==
                  AGXW_UAT_BACKEND_ERR_NOT_FOUND,
          "invalid root is freed and never published");

    platform.invalid_root_id = 0u;
    platform.fail_publish_id = 1u;
    check(agxw_uat_backend_context_create(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_PLATFORM && platform_status == -1002,
          "TTBAT publication status is preserved");
    check(platform.live_pages == 0u && backend.live_count == 0u,
          "publication failure rolls root allocation back");

    platform.fail_publish_id = 0u;
    check(agxw_uat_backend_context_create(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "context creates after recovered publication");
    platform.fail_unpublish_id = 1u;
    check(agxw_uat_backend_context_destroy(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_PLATFORM && platform_status == -1003,
          "TTBAT unpublication status is preserved");
    check(backend.live_count == 1u && platform.live_pages == 1u &&
              agxw_uat_backend_context_lookup(&backend, 1u, &context) ==
                  AGXW_UAT_BACKEND_OK,
          "failed unpublish retains ASID identity and physical root");
    platform.fail_unpublish_id = 0u;
    check(agxw_uat_backend_context_destroy(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_OK,
          "failed unpublication can be retried");
}

static void test_all_asids_and_arguments(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct fake_platform platform;
    int32_t platform_status;
    uint32_t i;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK,
          "ASID test configures root");
    check(agxw_uat_backend_context_create(&backend, 0u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "context zero remains kernel-only");
    check(agxw_uat_backend_context_create(
              &backend, AGXW_VM_MAX_USER_CONTEXTS + 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_ARGUMENT,
          "ASID above 63 rejected");
    for (i = 1u; i <= AGXW_VM_MAX_USER_CONTEXTS; i++) {
        check(agxw_uat_backend_context_create(&backend, i, &platform_status) ==
                  AGXW_UAT_BACKEND_OK,
              "each hardware ASID publishes");
    }
    check(backend.live_count == 63u && platform.live_pages == 63u,
          "all 63 user roots can coexist");
    check(agxw_uat_backend_context_create(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_STATE,
          "duplicate ASID publication refused");
    for (i = 1u; i <= AGXW_VM_MAX_USER_CONTEXTS; i++) {
        check(agxw_uat_backend_context_destroy(&backend, i,
                                               &platform_status) ==
                  AGXW_UAT_BACKEND_OK,
              "each hardware ASID unpublishes");
    }
    check(backend.live_count == 0u && platform.live_pages == 0u,
          "all 63 roots are reclaimed");
    check(agxw_uat_backend_context_destroy(&backend, 1u, &platform_status) ==
              AGXW_UAT_BACKEND_ERR_NOT_FOUND,
          "double destroy refused");
}

static void test_retained_sparse_replay(void)
{
    struct agxw_uat_backend backend;
    struct agxw_uat_platform_ops ops;
    struct fake_platform platform;
    uint64_t ttbr0;
    uint64_t ttbr1;
    uint64_t saved_ttbr0;
    uint64_t saved_ttbr1;
    int32_t platform_status;

    init_backend(&backend, &platform, &ops);
    check(agxw_uat_backend_configure_kernel_root(&backend, 0x8000000u) ==
              AGXW_UAT_BACKEND_OK,
          "replay configures inherited kernel root");
    check(agxw_uat_backend_context_create(&backend, 2u, &platform_status) ==
              AGXW_UAT_BACKEND_OK &&
              agxw_uat_backend_context_create(
                  &backend, 61u, &platform_status) ==
                  AGXW_UAT_BACKEND_OK,
          "replay creates sparse retained contexts");
    saved_ttbr0 = backend.contexts[1].ttbr0;
    saved_ttbr1 = backend.contexts[1].ttbr1;
    check(agxw_uat_backend_replay_validate(&backend) ==
              AGXW_UAT_BACKEND_OK,
          "sparse retained model validates before replay");
    check(agxw_uat_backend_replay_slot(
              &backend, 1u, &ttbr0, &ttbr1) == AGXW_UAT_BACKEND_OK &&
              ttbr0 == 0u && ttbr1 == 0u,
          "FREE slot materializes as an exact zero pair");
    check(agxw_uat_backend_replay_slot(
              &backend, 2u, &ttbr0, &ttbr1) == AGXW_UAT_BACKEND_OK &&
              ttbr0 == saved_ttbr0 && ttbr1 == saved_ttbr1,
          "PUBLISHED slot preserves its exact retained pair");
    check(backend.live_count == 2u &&
              backend.contexts[1].root.cpu_cookie != 0u,
          "replay planning preserves roots, cookies and ownership");

    backend.live_count++;
    check(agxw_uat_backend_replay_validate(&backend) ==
              AGXW_UAT_BACKEND_ERR_STATE,
          "replay refuses a mismatched retained live count");
    backend.live_count--;
    backend.contexts[1].ttbr0 =
        ntasi_agx_uat_ttbr_encode(
            backend.contexts[1].root.physical_address, 3u);
    check(agxw_uat_backend_replay_validate(&backend) ==
              AGXW_UAT_BACKEND_ERR_STATE,
          "replay refuses an ASID-corrupt retained pair");
    check(agxw_uat_backend_replay_slot(
              &backend, 2u, &ttbr0, &ttbr1) ==
              AGXW_UAT_BACKEND_ERR_STATE &&
              ttbr0 == 0u && ttbr1 == 0u,
          "corrupt replay slot fails closed with zero outputs");
    backend.contexts[1].ttbr0 = saved_ttbr0;
    check(agxw_uat_backend_replay_validate(&backend) ==
              AGXW_UAT_BACKEND_OK,
          "restored sparse retained model validates again");
}

int main(void)
{
    test_configuration_and_preflight();
    test_create_publish_destroy_order();
    test_failure_transactions();
    test_vidmm_root_rebinding();
    test_per_context_root_migration();
    test_all_asids_and_arguments();
    test_retained_sparse_replay();
    printf("agxw-uat-backend: OK (%d checks)\n", g_checks);
    return 0;
}
