// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum accept_result {
    ACCEPT_SPURIOUS,
    ACCEPT_LINE,
};

enum repost_result {
    REPOST_STALE,
    REPOSTED,
    REPOST_ALREADY_UNREAD,
};

struct bridge {
    bool reflection_pending;
    bool event_unread;
    bool eoi_accepted;
    bool hal_deferred;
    uint8_t line_priority;
    uint8_t current_priority;
    uint32_t reposts;
    uint32_t completions;
    uint32_t dispatches;
    uint32_t spurious;
};

static bool deliverable(const struct bridge *bridge)
{
    /* Unknown priority stays fail-open, matching hardware-line admission. */
    return bridge->line_priority == 0 ||
           bridge->line_priority > bridge->current_priority;
}

static enum repost_result m1n1_repost(struct bridge *bridge)
{
    if (!bridge->reflection_pending)
        return REPOST_STALE;
    if (bridge->event_unread)
        return REPOST_ALREADY_UNREAD;
    bridge->event_unread = true;
    bridge->reposts++;
    return REPOSTED;
}

static void hal_try_repost(struct bridge *bridge)
{
    enum repost_result result;

    if (!bridge->hal_deferred || !deliverable(bridge))
        return;
    result = m1n1_repost(bridge);
    assert(result == REPOST_STALE || result == REPOSTED ||
           result == REPOST_ALREADY_UNREAD);
    bridge->hal_deferred = false;
}

static enum accept_result hal_accept_timer(
    struct bridge *bridge, bool priority_drops_before_publish)
{
    assert(bridge->reflection_pending);
    assert(bridge->event_unread);
    bridge->event_unread = false;

    if (!deliverable(bridge)) {
        /* Model the only publication race that can lose the later IRQL edge. */
        if (priority_drops_before_publish)
            bridge->current_priority = 0;
        bridge->hal_deferred = true;
        hal_try_repost(bridge);
        bridge->spurious++;
        return ACCEPT_SPURIOUS;
    }

    bridge->hal_deferred = false;
    bridge->dispatches++;
    return ACCEPT_LINE;
}

static void hal_set_priority(struct bridge *bridge, uint8_t priority)
{
    bridge->current_priority = priority;
    hal_try_repost(bridge);
}

static void guest_rearm(struct bridge *bridge)
{
    bridge->reflection_pending = false;
    bridge->event_unread = false;
    bridge->eoi_accepted = false;
}

static bool m1n1_complete_consumed(struct bridge *bridge)
{
    if (!bridge->reflection_pending || bridge->event_unread ||
        bridge->eoi_accepted)
        return false;
    bridge->eoi_accepted = true;
    bridge->completions++;
    return true;
}

static void m1n1_observe_deasserted(struct bridge *bridge)
{
    if (!bridge->reflection_pending || bridge->event_unread)
        return;
    guest_rearm(bridge);
}

static struct bridge blocked_timer(void)
{
    return (struct bridge){
        .reflection_pending = true,
        .event_unread = true,
        .line_priority = 13,
        .current_priority = 13,
    };
}

static void test_equal_priority_defers_until_irql_drop(void)
{
    struct bridge bridge = blocked_timer();

    assert(hal_accept_timer(&bridge, false) == ACCEPT_SPURIOUS);
    assert(bridge.hal_deferred);
    assert(!bridge.event_unread);
    hal_set_priority(&bridge, 12);
    assert(!bridge.hal_deferred);
    assert(bridge.event_unread);
    assert(bridge.reposts == 1);
    assert(hal_accept_timer(&bridge, false) == ACCEPT_LINE);
    assert(bridge.dispatches == 1);
}

static void test_priority_drop_racing_deferred_publish_is_closed(void)
{
    struct bridge bridge = blocked_timer();

    assert(hal_accept_timer(&bridge, true) == ACCEPT_SPURIOUS);
    assert(!bridge.hal_deferred);
    assert(bridge.event_unread);
    assert(bridge.reposts == 1);
    assert(hal_accept_timer(&bridge, false) == ACCEPT_LINE);
}

static void test_rearm_before_repost_cancels_stale_hal_state(void)
{
    struct bridge bridge = blocked_timer();

    assert(hal_accept_timer(&bridge, false) == ACCEPT_SPURIOUS);
    guest_rearm(&bridge);
    hal_set_priority(&bridge, 0);
    assert(!bridge.hal_deferred);
    assert(!bridge.event_unread);
    assert(bridge.reposts == 0);
}

static void test_repost_is_idempotent_when_event_is_already_unread(void)
{
    struct bridge bridge = blocked_timer();

    assert(hal_accept_timer(&bridge, false) == ACCEPT_SPURIOUS);
    bridge.event_unread = true;
    hal_set_priority(&bridge, 0);
    assert(!bridge.hal_deferred);
    assert(bridge.event_unread);
    assert(bridge.reposts == 0);
}

static void test_unknown_priority_remains_fail_open(void)
{
    struct bridge bridge = blocked_timer();

    bridge.line_priority = 0;
    assert(hal_accept_timer(&bridge, false) == ACCEPT_LINE);
    assert(!bridge.hal_deferred);
    assert(bridge.dispatches == 1);
}

static void test_eoi_completion_is_generation_exact(void)
{
    struct bridge bridge = blocked_timer();

    assert(!m1n1_complete_consumed(&bridge));
    bridge.current_priority = 0;
    assert(hal_accept_timer(&bridge, false) == ACCEPT_LINE);
    assert(m1n1_complete_consumed(&bridge));
    assert(bridge.reflection_pending);
    assert(!m1n1_complete_consumed(&bridge));
    assert(bridge.completions == 1);
    m1n1_observe_deasserted(&bridge);
    assert(!bridge.reflection_pending);
}

static void test_late_eoi_preserves_a_new_unread_generation(void)
{
    struct bridge bridge = blocked_timer();

    bridge.current_priority = 0;
    assert(hal_accept_timer(&bridge, false) == ACCEPT_LINE);
    guest_rearm(&bridge); /* A timer write completed the old generation. */
    bridge.reflection_pending = true;
    bridge.event_unread = true; /* The newly programmed deadline fired. */
    assert(!m1n1_complete_consumed(&bridge));
    assert(bridge.reflection_pending);
    assert(bridge.event_unread);
    assert(bridge.completions == 0);
}

int main(void)
{
    test_equal_priority_defers_until_irql_drop();
    test_priority_drop_racing_deferred_publish_is_closed();
    test_rearm_before_repost_cancels_stale_hal_state();
    test_repost_is_idempotent_when_event_is_already_unread();
    test_unknown_priority_remains_fail_open();
    test_eoi_completion_is_generation_exact();
    test_late_eoi_preserves_a_new_unread_generation();
    puts("aic_timer_priority_bridge: all tests passed");
    return 0;
}
