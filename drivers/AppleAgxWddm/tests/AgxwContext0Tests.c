/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_context0.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-context0: FAIL: %s\n", what);
        exit(1);
    }
}

enum event {
    EV_PREPARE = 1,
    EV_ALLOCATE,
    EV_PUBLISH,
    EV_TLBI,
    EV_CONFIGURE,
    EV_UNCONFIGURE,
    EV_UNPUBLISH,
    EV_FREE,
};

struct fake {
    uint32_t events[32];
    uint32_t event_count;
    enum event fail;
    enum event fail_after;
    uint64_t published_ttbr0;
    uint64_t published_ttbr1;
};

static void event(struct fake *fake, enum event value)
{
    fake->events[fake->event_count++] = (uint32_t)value;
}

static int32_t prepare(void *context)
{
    struct fake *fake = (struct fake *)context;
    event(fake, EV_PREPARE);
    return fake->fail == EV_PREPARE ? -101 : 0;
}

static int32_t allocate(void *context, struct agxw_context0_page *page)
{
    struct fake *fake = (struct fake *)context;
    event(fake, EV_ALLOCATE);
    if (fake->fail == EV_ALLOCATE) {
        return -102;
    }
    *page = (struct agxw_context0_page){
        .physical_address = UINT64_C(0x20000000),
        .cpu_cookie = UINT64_C(0xfeed),
    };
    return 0;
}

static void free_root(void *context, const struct agxw_context0_page *page)
{
    struct fake *fake = (struct fake *)context;
    check(page->cpu_cookie == UINT64_C(0xfeed), "free owns exact root");
    event(fake, EV_FREE);
}

static int32_t publish(void *context, uint64_t ttbr0, uint64_t ttbr1)
{
    struct fake *fake = (struct fake *)context;
    event(fake, EV_PUBLISH);
    fake->published_ttbr0 = ttbr0;
    fake->published_ttbr1 = ttbr1;
    return fake->fail == EV_PUBLISH ? -103 : 0;
}

static int32_t unpublish(void *context)
{
    struct fake *fake = (struct fake *)context;
    event(fake, EV_UNPUBLISH);
    return fake->fail == EV_UNPUBLISH ? -104 : 0;
}

static void tlbi(void *context)
{
    struct fake *fake = (struct fake *)context;
    event(fake, EV_TLBI);
}

static int32_t configure(void *context, uint64_t physical)
{
    struct fake *fake = (struct fake *)context;
    check(physical == UINT64_C(0x30000000),
          "user roots inherit exact kernel TTBR1");
    event(fake, EV_CONFIGURE);
    if (fake->fail == EV_CONFIGURE) {
        fake->fail = fake->fail_after;
        return -105;
    }
    return 0;
}

static int32_t unconfigure(void *context)
{
    struct fake *fake = (struct fake *)context;
    event(fake, EV_UNCONFIGURE);
    return fake->fail == EV_UNCONFIGURE ? -106 : 0;
}

static void init(struct fake *fake, struct agxw_context0_ops *ops)
{
    memset(fake, 0, sizeof(*fake));
    memset(ops, 0, sizeof(*ops));
    ops->context = fake;
    ops->prepare_handoff = prepare;
    ops->allocate_root = allocate;
    ops->free_root = free_root;
    ops->publish = publish;
    ops->unpublish = unpublish;
    ops->tlbi = tlbi;
    ops->configure_users = configure;
    ops->unconfigure_users = unconfigure;
}

static void test_success_and_stop(void)
{
    static const uint32_t expected[] = {
        EV_PREPARE, EV_ALLOCATE, EV_PUBLISH, EV_TLBI, EV_CONFIGURE,
        EV_UNCONFIGURE, EV_UNPUBLISH, EV_TLBI, EV_FREE,
    };
    struct agxw_context0_state state;
    struct agxw_context0_ops ops;
    struct fake fake;
    uint32_t i;

    init(&fake, &ops);
    agxw_context0_state_init(&state);
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_OK,
          "complete context-0 starts");
    check(state.started == 1u && state.root_allocated == 1u &&
              state.published == 1u && state.users_configured == 1u,
          "success owns every layer");
    check(fake.published_ttbr0 == UINT64_C(0x20000001) &&
              fake.published_ttbr1 == UINT64_C(0x30000001),
          "slot zero receives encoded ASID-zero roots");
    check(agxw_context0_stop(&state, &ops) == AGXW_CONTEXT0_OK,
          "complete context-0 stops");
    check(state.started == 0u && state.root_allocated == 0u &&
              state.published == 0u && state.users_configured == 0u,
          "stop releases every layer");
    check(fake.event_count == sizeof(expected) / sizeof(expected[0]),
          "success has exact callback count");
    for (i = 0; i < fake.event_count; i++) {
        check(fake.events[i] == expected[i], "transaction order exact");
    }
    check(agxw_context0_stop(&state, &ops) == AGXW_CONTEXT0_OK,
          "stopped context is idempotent");
}

static void test_preflight_and_roots(void)
{
    struct agxw_context0_state state;
    struct agxw_context0_ops ops;
    struct fake fake;

    init(&fake, &ops);
    agxw_context0_state_init(&state);
    ops.unpublish = NULL;
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_ERR_PLATFORM_UNAVAILABLE &&
              fake.event_count == 0u,
          "incomplete backend is inert");
    init(&fake, &ops);
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000001)) ==
              AGXW_CONTEXT0_ERR_ARGUMENT && fake.event_count == 0u,
          "misaligned inherited root rejected before callbacks");
    init(&fake, &ops);
    fake.fail = EV_ALLOCATE;
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_ERR_PLATFORM &&
              state.start_platform_status == -102 &&
              state.root_allocated == 0u,
          "allocation failure owns nothing");
}

static void test_publish_and_configure_rollback(void)
{
    struct agxw_context0_state state;
    struct agxw_context0_ops ops;
    struct fake fake;

    init(&fake, &ops);
    agxw_context0_state_init(&state);
    fake.fail = EV_PUBLISH;
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_ERR_PLATFORM,
          "publish failure reported");
    check(state.root_allocated == 0u && fake.events[3] == EV_FREE,
          "unpublished root is freed");

    init(&fake, &ops);
    agxw_context0_state_init(&state);
    fake.fail = EV_CONFIGURE;
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_ERR_PLATFORM,
          "user-configure failure reported");
    check(state.root_allocated == 0u && state.published == 0u &&
              fake.events[5] == EV_UNPUBLISH &&
              fake.events[6] == EV_TLBI && fake.events[7] == EV_FREE,
          "configure failure reverses publication");
}

static void test_failed_rollback_retains_root(void)
{
    struct agxw_context0_state state;
    struct agxw_context0_ops ops;
    struct fake fake;

    init(&fake, &ops);
    agxw_context0_state_init(&state);
    fake.fail = EV_CONFIGURE;
    fake.fail_after = EV_UNPUBLISH;
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_ERR_ROLLBACK,
          "failed configure rollback is distinct");
    check(state.start_platform_status == -105 &&
              state.platform_status == -104 &&
              state.users_configured == 0u && state.published == 1u &&
              state.root_allocated == 1u,
          "failed start rollback retains published root and both errors");
    fake.fail = 0;
    check(agxw_context0_stop(&state, &ops) == AGXW_CONTEXT0_OK,
          "failed start rollback can be retried");

    init(&fake, &ops);
    agxw_context0_state_init(&state);
    check(agxw_context0_start(&state, &ops, UINT64_C(0x30000000)) ==
              AGXW_CONTEXT0_OK,
          "retention setup starts");
    fake.fail = EV_UNPUBLISH;
    check(agxw_context0_stop(&state, &ops) == AGXW_CONTEXT0_ERR_STOP,
          "unpublish stop failure reported");
    check(state.users_configured == 0u && state.published == 1u &&
              state.root_allocated == 1u,
          "published root retained after failed stop");
    fake.fail = 0;
    check(agxw_context0_stop(&state, &ops) == AGXW_CONTEXT0_OK,
          "retained stop is retryable");
}

int main(void)
{
    test_success_and_stop();
    test_preflight_and_roots();
    test_publish_and_configure_rollback();
    test_failed_rollback_retains_root();
    printf("agxw-context0: OK (%d checks)\n", g_checks);
    return 0;
}
