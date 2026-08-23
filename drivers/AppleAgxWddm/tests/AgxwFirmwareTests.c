/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_firmware.h"

static int checks;

static void check(int condition, const char *what)
{
    checks++;
    if (!condition) {
        printf("agxw-firmware: FAIL: %s\n", what);
        exit(1);
    }
}

enum event {
    EVT_BUILD = 1,
    EVT_HEAP,
    EVT_BOOT,
    EVT_AUTO,
    EVT_FW_EP,
    EVT_DB_EP,
    EVT_INIT,
    EVT_DEVCTRL,
    EVT_KICK,
    EVT_COMMIT,
    EVT_QUIESCE,
    EVT_HEAP_RELEASE,
    EVT_INIT_RELEASE,
};

struct fixture {
    int events[32];
    int event_count;
    int fail_event;
};

static int32_t event(struct fixture *fixture, int value)
{
    fixture->events[fixture->event_count++] = value;
    return fixture->fail_event == value ? -value : 0;
}

static int32_t build(void *context, uint64_t *root)
{
    struct fixture *fixture = (struct fixture *)context;
    int32_t status = event(fixture, EVT_BUILD);
    if (status == 0) {
        *root = UINT64_C(0xffffffa000000000);
    }
    return status;
}
#define SIMPLE(NAME, VALUE)                                                     \
    static int32_t NAME(void *context)                                          \
    {                                                                            \
        return event((struct fixture *)context, VALUE);                          \
    }
SIMPLE(init_heap, EVT_HEAP)
SIMPLE(boot, EVT_BOOT)
SIMPLE(enable_auto, EVT_AUTO)
SIMPLE(fw_ep, EVT_FW_EP)
SIMPLE(db_ep, EVT_DB_EP)
SIMPLE(devctrl, EVT_DEVCTRL)
SIMPLE(kick, EVT_KICK)
SIMPLE(commit, EVT_COMMIT)
SIMPLE(quiesce, EVT_QUIESCE)
SIMPLE(release_heap, EVT_HEAP_RELEASE)
SIMPLE(release_init, EVT_INIT_RELEASE)

static int32_t send_init(void *context, uint64_t root)
{
    check(root == UINT64_C(0xffffffa000000000),
          "INIT receives the built root DVA");
    return event((struct fixture *)context, EVT_INIT);
}

static void setup(struct fixture *fixture, struct agxw_firmware_ops *ops)
{
    memset(fixture, 0, sizeof(*fixture));
    memset(ops, 0, sizeof(*ops));
    ops->context = fixture;
    ops->build_initdata = build;
    ops->release_initdata = release_init;
    ops->initialize_heaps = init_heap;
    ops->release_heaps = release_heap;
    ops->boot_rtkit = boot;
    ops->quiesce_rtkit = quiesce;
    ops->enable_power_auto = enable_auto;
    ops->start_firmware_endpoint = fw_ep;
    ops->start_doorbell_endpoint = db_ep;
    ops->send_init = send_init;
    ops->send_device_control_doorbell = devctrl;
    ops->send_kick_firmware_doorbell = kick;
    ops->commit_power = commit;
}

static void test_complete_order(void)
{
    static const int expected[] = {
        EVT_BUILD, EVT_HEAP, EVT_BOOT, EVT_AUTO, EVT_FW_EP, EVT_DB_EP,
        EVT_INIT, EVT_DEVCTRL, EVT_KICK, EVT_COMMIT,
        EVT_QUIESCE, EVT_HEAP_RELEASE, EVT_INIT_RELEASE,
    };
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;
    size_t index;

    setup(&fixture, &ops);
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) == AGXW_FIRMWARE_OK,
          "complete transaction starts");
    check(state.started != 0u && state.power_committed != 0u,
          "success publishes started only after commit");
    check(agxw_firmware_stop(&state, &ops) == AGXW_FIRMWARE_OK,
          "complete transaction stops");
    check(state.started == 0u && state.initdata_ready == 0u,
          "stop releases firmware ownership");
    check(fixture.event_count == (int)(sizeof(expected) / sizeof(expected[0])),
          "complete callback count");
    for (index = 0; index < sizeof(expected) / sizeof(expected[0]); index++) {
        check(fixture.events[index] == expected[index],
              "source-verified callback order");
    }
}

static void test_pre_init_failure_releases_without_quiesce(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    fixture.fail_event = EVT_HEAP;
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) ==
              AGXW_FIRMWARE_ERR_PLATFORM,
          "heap failure reported");
    check(fixture.event_count == 3 &&
              fixture.events[2] == EVT_INIT_RELEASE,
          "pre-boot failure releases graph without fake quiesce");
}

static void test_partial_build_failure_releases_prefix(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    fixture.fail_event = EVT_BUILD;
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) ==
              AGXW_FIRMWARE_ERR_PLATFORM,
          "partial graph build failure reported");
    check(fixture.event_count == 2 &&
              fixture.events[1] == EVT_INIT_RELEASE,
          "partial graph build prefix is released");
}

static void test_post_boot_failure_quiesces_first(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    fixture.fail_event = EVT_DEVCTRL;
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) ==
              AGXW_FIRMWARE_ERR_PLATFORM,
          "post-INIT failure reported");
    check(fixture.events[fixture.event_count - 3] == EVT_QUIESCE &&
              fixture.events[fixture.event_count - 2] == EVT_HEAP_RELEASE &&
              fixture.events[fixture.event_count - 1] == EVT_INIT_RELEASE,
          "post-INIT cleanup proves quiescence before DMA backing release");
    check(state.initdata_ready == 0u && state.rtkit_booted == 0u,
          "successful failure cleanup leaves nothing retained");
}

static void test_partial_boot_failure_quiesces_first(void)
{
    static const int expected[] = {
        EVT_BUILD, EVT_HEAP, EVT_BOOT, EVT_QUIESCE,
        EVT_HEAP_RELEASE, EVT_INIT_RELEASE,
    };
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;
    size_t index;

    setup(&fixture, &ops);
    fixture.fail_event = EVT_BOOT;
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) ==
              AGXW_FIRMWARE_ERR_PLATFORM,
          "partial RTKit boot failure reported");
    check(fixture.event_count ==
              (int)(sizeof(expected) / sizeof(expected[0])),
          "partial RTKit boot has a complete cleanup sequence");
    for (index = 0; index < sizeof(expected) / sizeof(expected[0]); index++) {
        check(fixture.events[index] == expected[index],
              "partial RTKit boot quiesces before releasing DMA backing");
    }
    check(state.rtkit_booted == 0u && state.heaps_ready == 0u &&
              state.initdata_ready == 0u,
          "partial RTKit boot cleanup leaves nothing retained");
}

static void test_quiesce_failure_retains_everything(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    fixture.fail_event = EVT_QUIESCE;
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) == AGXW_FIRMWARE_OK,
          "quiesce-failure setup starts");
    check(agxw_firmware_stop(&state, &ops) ==
              AGXW_FIRMWARE_ERR_RECOVERY_REQUIRED,
          "failed quiesce is a retained recovery state");
    check(state.rtkit_booted != 0u && state.heaps_ready != 0u &&
              state.initdata_ready != 0u && state.recovery_required != 0u,
          "failed quiesce retains all DMA prerequisites");
    fixture.fail_event = 0;
    check(agxw_firmware_stop(&state, &ops) == AGXW_FIRMWARE_OK,
          "retained teardown can be retried");
}

static void test_incomplete_backend_is_inert(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    ops.commit_power = NULL;
    agxw_firmware_state_init(&state);
    check(agxw_firmware_start(&state, &ops) ==
              AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE,
          "incomplete backend refused");
    check(fixture.event_count == 0,
          "incomplete firmware backend is inert");
}

static void retained_state(struct agxw_firmware_state *state)
{
    agxw_firmware_state_init(state);
    state->root_device_address = UINT64_C(0xffffffa000000000);
    state->initdata_ready = 1u;
    state->heaps_ready = 1u;
    state->rtkit_booted = 1u;
    state->started = 1u;
    state->recovery_required = 1u;
}

static void test_retained_restart_order_and_ownership(void)
{
    static const int expected[] = {
        EVT_BOOT, EVT_AUTO, EVT_FW_EP, EVT_DB_EP, EVT_INIT,
        EVT_DEVCTRL, EVT_KICK, EVT_COMMIT,
    };
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;
    size_t index;

    setup(&fixture, &ops);
    retained_state(&state);
    check(agxw_firmware_restart_retained(&state, &ops) ==
              AGXW_FIRMWARE_OK,
          "retained graph restart succeeds");
    check(state.started != 0u && state.initdata_ready != 0u &&
              state.heaps_ready != 0u && state.recovery_required == 0u,
          "retained restart publishes new epoch without releasing backing");
    check(fixture.event_count ==
              (int)(sizeof(expected) / sizeof(expected[0])),
          "retained restart callback count");
    for (index = 0u; index < sizeof(expected) / sizeof(expected[0]); index++)
        check(fixture.events[index] == expected[index],
              "retained restart tail order");
}

static void test_retained_restart_failure_is_retryable(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    retained_state(&state);
    fixture.fail_event = EVT_DEVCTRL;
    check(agxw_firmware_restart_retained(&state, &ops) ==
              AGXW_FIRMWARE_ERR_PLATFORM,
          "retained restart platform failure reported");
    check(fixture.events[fixture.event_count - 1] == EVT_QUIESCE &&
              state.started == 0u && state.rtkit_booted == 0u &&
              state.initdata_ready != 0u && state.heaps_ready != 0u &&
              state.recovery_required != 0u,
          "failed retained restart quiesces but keeps backing");
    fixture.fail_event = 0;
    fixture.event_count = 0;
    check(agxw_firmware_restart_retained(&state, &ops) ==
              AGXW_FIRMWARE_OK && state.started != 0u,
          "failed retained restart is idempotently retryable");
}

static void test_retained_restart_quiesce_failure_keeps_obligation(void)
{
    struct agxw_firmware_state state;
    struct agxw_firmware_ops ops;
    struct fixture fixture;

    setup(&fixture, &ops);
    retained_state(&state);
    fixture.fail_event = EVT_QUIESCE;
    /* Force a failure after RTKit boot so cleanup itself hits QUIESCE. */
    ops.send_device_control_doorbell = NULL;
    check(agxw_firmware_restart_retained(&state, &ops) ==
              AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE,
          "incomplete retained backend remains inert");
    ops.send_device_control_doorbell = devctrl;
    fixture.fail_event = EVT_DEVCTRL;
    /* The generic fixture can fail one event at a time; make quiesce fail by
     * swapping the callback while the primary failure remains DEVCTRL. */
    ops.quiesce_rtkit = devctrl;
    check(agxw_firmware_restart_retained(&state, &ops) ==
              AGXW_FIRMWARE_ERR_RECOVERY_REQUIRED &&
              state.rtkit_booted != 0u && state.initdata_ready != 0u &&
              state.heaps_ready != 0u && state.recovery_required != 0u,
          "failed cleanup retains exact RTKit/backing obligation");
}

int main(void)
{
    test_complete_order();
    test_pre_init_failure_releases_without_quiesce();
    test_partial_build_failure_releases_prefix();
    test_partial_boot_failure_quiesces_first();
    test_post_boot_failure_quiesces_first();
    test_quiesce_failure_retains_everything();
    test_incomplete_backend_is_inert();
    test_retained_restart_order_and_ownership();
    test_retained_restart_failure_is_retryable();
    test_retained_restart_quiesce_failure_keeps_obligation();
    printf("agxw-firmware: OK (%d checks)\n", checks);
    return 0;
}
