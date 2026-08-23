/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic_native_doorbell.h"

#include <assert.h>
#include <stdint.h>

static void finish_eoi(struct ntasi_aic_native_doorbell *doorbell,
                       const struct ntasi_aic_native_doorbell_token *token)
{
    assert(ntasi_aic_native_doorbell_eoi_sw_clear(doorbell, token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_eoi_complete(doorbell, token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_eoi_check(doorbell, token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_eoi_reassert(doorbell, token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_eoi_unmask(doorbell, token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_invariant(doorbell));
}

enum producer_kind {
    PRODUCER_IPI,
    PRODUCER_TIMER,
    PRODUCER_FORWARD,
};

static void inject_work(struct ntasi_aic_native_doorbell *doorbell,
                        enum producer_kind producer, uint32_t position)
{
    switch (producer) {
    case PRODUCER_IPI:
        assert(ntasi_aic_native_doorbell_post_ipi(doorbell, 8 + position) ==
               NTASI_AIC_NATIVE_DOORBELL_OK);
        break;
    case PRODUCER_TIMER:
        assert(ntasi_aic_native_doorbell_post_timer(
                   doorbell, NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS) ==
               NTASI_AIC_NATIVE_DOORBELL_OK);
        break;
    case PRODUCER_FORWARD:
        assert(ntasi_aic_native_doorbell_post_forward(doorbell, 100 + position) ==
               NTASI_AIC_NATIVE_DOORBELL_OK);
        break;
    }
}

static void test_producer_race_positions(void)
{
    enum producer_kind producer;
    uint32_t position;

    /* Every slot around SW_CLEAR, the sequence check, and MASK_CLEAR. */
    for (producer = PRODUCER_IPI; producer <= PRODUCER_FORWARD; ++producer) {
        for (position = 0; position < 6; ++position) {
            struct ntasi_aic_native_doorbell doorbell;
            struct ntasi_aic_native_doorbell_token token;
            struct ntasi_aic_native_doorbell_token next_token;

            assert(ntasi_aic_native_doorbell_init(&doorbell, 1920) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            assert(ntasi_aic_native_doorbell_post_ipi(&doorbell, 7) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            assert(ntasi_aic_native_doorbell_accept(
                       &doorbell, doorbell.raw_event, &token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            assert(token.kind == NTASI_AIC_NATIVE_DOORBELL_WORK_IPI);
            assert(token.ipi_class == 7);
            assert(doorbell.masked && doorbell.active);

            if (position == 0)
                inject_work(&doorbell, producer, position);
            assert(ntasi_aic_native_doorbell_eoi_sw_clear(&doorbell, &token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            if (position == 1)
                inject_work(&doorbell, producer, position);
            assert(ntasi_aic_native_doorbell_eoi_complete(&doorbell, &token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            if (position == 2)
                inject_work(&doorbell, producer, position);
            assert(ntasi_aic_native_doorbell_eoi_check(&doorbell, &token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            if (position == 3)
                inject_work(&doorbell, producer, position);
            assert(ntasi_aic_native_doorbell_eoi_reassert(&doorbell, &token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            if (position == 4)
                inject_work(&doorbell, producer, position);
            assert(ntasi_aic_native_doorbell_eoi_unmask(&doorbell, &token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            if (position == 5)
                inject_work(&doorbell, producer, position);
            assert(ntasi_aic_native_doorbell_invariant(&doorbell));
            assert(ntasi_aic_native_doorbell_has_work(&doorbell));
            assert(doorbell.sw_pending);

            assert(ntasi_aic_native_doorbell_accept(
                       &doorbell, doorbell.raw_event, &next_token) ==
                   NTASI_AIC_NATIVE_DOORBELL_OK);
            if (producer == PRODUCER_IPI) {
                assert(next_token.kind == NTASI_AIC_NATIVE_DOORBELL_WORK_IPI);
                assert(next_token.ipi_class == 8 + position);
            } else if (producer == PRODUCER_TIMER) {
                assert(next_token.kind ==
                       NTASI_AIC_NATIVE_DOORBELL_WORK_TIMER_PHYS);
            } else {
                assert(next_token.kind ==
                       NTASI_AIC_NATIVE_DOORBELL_WORK_FORWARD);
                assert(next_token.logical_line == 100 + position);
            }
            finish_eoi(&doorbell, &next_token);
            assert(!ntasi_aic_native_doorbell_has_work(&doorbell));
            assert(!doorbell.sw_pending);
        }
    }
}

static void test_compound_token_and_coalesced_ipi(void)
{
    struct ntasi_aic_native_doorbell doorbell;
    struct ntasi_aic_native_doorbell_token token;
    struct ntasi_aic_native_doorbell_token bad_token;
    struct ntasi_aic_native_doorbell_token next_token;

    assert(ntasi_aic_native_doorbell_init(&doorbell, 1920) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_post_ipi(&doorbell, 2) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event + 1,
                                            &token) ==
           NTASI_AIC_NATIVE_DOORBELL_ERR_EVENT);
    assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event,
                                            &token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    bad_token = token;
    bad_token.logical_line += 1;
    assert(ntasi_aic_native_doorbell_eoi_sw_clear(&doorbell, &bad_token) ==
           NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN);
    assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event,
                                            &next_token) ==
           NTASI_AIC_NATIVE_DOORBELL_ERR_STATE);

    /* Duplicate same-class posts coalesce in the bitmap but advance seq. */
    assert(ntasi_aic_native_doorbell_post_ipi(&doorbell, 2) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_post_ipi(&doorbell, 2) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(doorbell.pending_ipi_mask == (UINT32_C(1) << 2));
    finish_eoi(&doorbell, &token);
    assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event,
                                            &next_token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(next_token.kind == NTASI_AIC_NATIVE_DOORBELL_WORK_IPI);
    assert(next_token.ipi_class == 2);
    finish_eoi(&doorbell, &next_token);
    assert(!ntasi_aic_native_doorbell_has_work(&doorbell));

    /* A token from the completed transaction cannot be replayed. */
    assert(ntasi_aic_native_doorbell_eoi_sw_clear(&doorbell, &token) ==
           NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN);
}

static void test_timer_state_and_explicit_cancel(void)
{
    struct ntasi_aic_native_doorbell doorbell;
    struct ntasi_aic_native_doorbell_token token;

    assert(ntasi_aic_native_doorbell_init(&doorbell, 1920) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_post_timer(
               &doorbell, NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event,
                                            &token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(token.kind == NTASI_AIC_NATIVE_DOORBELL_WORK_TIMER_VIRT);
    finish_eoi(&doorbell, &token);

    assert(ntasi_aic_native_doorbell_post_forward(&doorbell, 77) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event,
                                            &token) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_post_timer(
               &doorbell, NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_cancel_timer(
               &doorbell, NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    finish_eoi(&doorbell, &token);
    assert(doorbell.timer_cancel_count == 1);
    assert(!ntasi_aic_native_doorbell_has_work(&doorbell));
    assert(!doorbell.sw_pending);
}

static void test_forward_queue_capacity_and_order(void)
{
    struct ntasi_aic_native_doorbell doorbell;
    struct ntasi_aic_native_doorbell_token token;
    uint32_t i;

    assert(ntasi_aic_native_doorbell_init(&doorbell, 1920) ==
           NTASI_AIC_NATIVE_DOORBELL_OK);
    for (i = 0; i < NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY; ++i)
        assert(ntasi_aic_native_doorbell_post_forward(&doorbell, 200 + i) ==
               NTASI_AIC_NATIVE_DOORBELL_OK);
    assert(ntasi_aic_native_doorbell_post_forward(&doorbell, 999) ==
           NTASI_AIC_NATIVE_DOORBELL_ERR_FULL);

    for (i = 0; i < NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY; ++i) {
        assert(ntasi_aic_native_doorbell_accept(&doorbell, doorbell.raw_event,
                                                &token) ==
               NTASI_AIC_NATIVE_DOORBELL_OK);
        assert(token.kind == NTASI_AIC_NATIVE_DOORBELL_WORK_FORWARD);
        assert(token.logical_line == 200 + i);
        finish_eoi(&doorbell, &token);
    }
    assert(!ntasi_aic_native_doorbell_has_work(&doorbell));
    assert(doorbell.forward_count == 0);
}

int main(void)
{
    test_producer_race_positions();
    test_compound_token_and_coalesced_ipi();
    test_timer_state_and_explicit_cancel();
    test_forward_queue_capacity_and_order();
    return 0;
}
