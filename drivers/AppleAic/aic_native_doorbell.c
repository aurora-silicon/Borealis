/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "aic_native_doorbell.h"

#include <limits.h>
#include <stddef.h>

static bool timer_kind_is_valid(uint32_t timer_kind)
{
    return timer_kind == NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS ||
           timer_kind == NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT;
}

static bool doorbell_is_ready(
    const struct ntasi_aic_native_doorbell *doorbell)
{
    return doorbell != NULL && doorbell->initialized;
}

static bool forward_queue_is_empty(
    const struct ntasi_aic_native_doorbell *doorbell)
{
    return doorbell->forward_count == 0;
}

static bool doorbell_has_work_internal(
    const struct ntasi_aic_native_doorbell *doorbell)
{
    return doorbell->pending_ipi_mask != 0 ||
           doorbell->pending_timer_mask != 0 || !forward_queue_is_empty(doorbell);
}

static void refresh_pending_sequence(
    struct ntasi_aic_native_doorbell *doorbell)
{
    if (!doorbell_has_work_internal(doorbell))
        doorbell->pending_seq = 0;
}

static int publish_pending(struct ntasi_aic_native_doorbell *doorbell)
{
    if (doorbell->post_seq == UINT64_MAX)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    ++doorbell->post_seq;
    doorbell->pending_seq = doorbell->post_seq;
    doorbell->sw_pending = true;
    ++doorbell->sw_set_count;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

static bool token_matches(
    const struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    const struct ntasi_aic_native_doorbell_token *active;

    if (!doorbell_is_ready(doorbell) || token == NULL || !doorbell->active ||
        !token->valid)
        return false;
    active = &doorbell->active_token;
    return active->raw_event == token->raw_event &&
           active->kind == token->kind &&
           active->logical_line == token->logical_line &&
           active->ipi_class == token->ipi_class &&
           active->post_seq == token->post_seq &&
           active->transaction_id == token->transaction_id;
}

static uint32_t first_set_bit(uint32_t mask)
{
    uint32_t bit;

    for (bit = 0; bit < NTASI_AIC_NATIVE_DOORBELL_IPI_CLASS_COUNT; ++bit) {
        if ((mask & (UINT32_C(1) << bit)) != 0)
            return bit;
    }
    return NTASI_AIC_NATIVE_DOORBELL_IPI_CLASS_COUNT;
}

static void select_work(struct ntasi_aic_native_doorbell *doorbell,
                        struct ntasi_aic_native_doorbell_token *token)
{
    uint32_t ipi_class;

    *token = (struct ntasi_aic_native_doorbell_token){
        .raw_event = doorbell->raw_event,
        .kind = NTASI_AIC_NATIVE_DOORBELL_WORK_SPURIOUS,
        .logical_line = 0,
        .ipi_class = UINT32_MAX,
        .post_seq = doorbell->post_seq,
        .transaction_id = doorbell->accepted_count,
        .valid = true,
    };
    ipi_class = first_set_bit(doorbell->pending_ipi_mask);
    if (ipi_class < NTASI_AIC_NATIVE_DOORBELL_IPI_CLASS_COUNT) {
        doorbell->pending_ipi_mask &= ~(UINT32_C(1) << ipi_class);
        token->kind = NTASI_AIC_NATIVE_DOORBELL_WORK_IPI;
        token->ipi_class = ipi_class;
        token->logical_line = NTASI_AIC_NATIVE_DOORBELL_LOGICAL_IPI_BASE |
                              ipi_class;
    } else if ((doorbell->pending_timer_mask &
                NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS) != 0) {
        doorbell->pending_timer_mask &=
            ~NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS;
        token->kind = NTASI_AIC_NATIVE_DOORBELL_WORK_TIMER_PHYS;
        token->logical_line = NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS;
    } else if ((doorbell->pending_timer_mask &
                NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT) != 0) {
        doorbell->pending_timer_mask &=
            ~NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT;
        token->kind = NTASI_AIC_NATIVE_DOORBELL_WORK_TIMER_VIRT;
        token->logical_line = NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT;
    } else if (!forward_queue_is_empty(doorbell)) {
        token->kind = NTASI_AIC_NATIVE_DOORBELL_WORK_FORWARD;
        token->logical_line = doorbell->forward_lines[doorbell->forward_head];
        doorbell->forward_head =
            (doorbell->forward_head + 1) % NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY;
        --doorbell->forward_count;
    }
    refresh_pending_sequence(doorbell);
}

static bool reassert_is_needed(
    const struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    return doorbell_has_work_internal(doorbell) ||
           (doorbell->pending_seq != 0 &&
            doorbell->pending_seq > token->post_seq);
}

int ntasi_aic_native_doorbell_init(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t private_irq)
{
    if (doorbell == NULL)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_ARGUMENT;
    if (private_irq < 4 || private_irq > NTASI_AIC_NATIVE_DOORBELL_EVENT_NUM_MASK)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_RANGE;
    *doorbell = (struct ntasi_aic_native_doorbell){
        .initialized = true,
        .private_irq = private_irq,
        .raw_event = (NTASI_AIC_NATIVE_DOORBELL_EVENT_TYPE_HW
                      << NTASI_AIC_NATIVE_DOORBELL_EVENT_TYPE_SHIFT) |
                     private_irq,
        .eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_IDLE,
    };
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

bool ntasi_aic_native_doorbell_has_work(
    const struct ntasi_aic_native_doorbell *doorbell)
{
    return doorbell_is_ready(doorbell) && doorbell_has_work_internal(doorbell);
}

bool ntasi_aic_native_doorbell_invariant(
    const struct ntasi_aic_native_doorbell *doorbell)
{
    if (!doorbell_is_ready(doorbell) ||
        doorbell->forward_count > NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY ||
        doorbell->forward_head >= NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY ||
        doorbell->forward_tail >= NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY ||
        (doorbell->pending_timer_mask &
         ~NTASI_AIC_NATIVE_DOORBELL_TIMER_MASK) != 0 ||
        doorbell->masked != doorbell->active)
        return false;
    if (doorbell_has_work_internal(doorbell) != (doorbell->pending_seq != 0))
        return false;
    if (!doorbell->active) {
        return doorbell->eoi_stage == NTASI_AIC_NATIVE_DOORBELL_EOI_IDLE &&
               !doorbell->active_token.valid && !doorbell->reassert_required;
    }
    return doorbell->eoi_stage >= NTASI_AIC_NATIVE_DOORBELL_EOI_ACTIVE &&
           doorbell->eoi_stage <= NTASI_AIC_NATIVE_DOORBELL_EOI_REASSERTED &&
           doorbell->active_token.valid &&
           doorbell->active_token.raw_event == doorbell->raw_event &&
           doorbell->active_token.transaction_id != 0;
}

int ntasi_aic_native_doorbell_post_ipi(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t ipi_class)
{
    uint32_t old_pending_ipi_mask;
    int status;

    if (!doorbell_is_ready(doorbell))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    if (ipi_class >= NTASI_AIC_NATIVE_DOORBELL_IPI_CLASS_COUNT)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_RANGE;
    old_pending_ipi_mask = doorbell->pending_ipi_mask;
    doorbell->pending_ipi_mask |= UINT32_C(1) << ipi_class;
    status = publish_pending(doorbell);
    if (status != NTASI_AIC_NATIVE_DOORBELL_OK)
        doorbell->pending_ipi_mask = old_pending_ipi_mask;
    return status;
}

int ntasi_aic_native_doorbell_post_timer(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t timer_kind)
{
    uint32_t old_pending_timer_mask;
    int status;

    if (!doorbell_is_ready(doorbell))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    if (!timer_kind_is_valid(timer_kind))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_RANGE;
    old_pending_timer_mask = doorbell->pending_timer_mask;
    doorbell->pending_timer_mask |= timer_kind;
    status = publish_pending(doorbell);
    if (status != NTASI_AIC_NATIVE_DOORBELL_OK)
        doorbell->pending_timer_mask = old_pending_timer_mask;
    return status;
}

int ntasi_aic_native_doorbell_cancel_timer(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t timer_kind)
{
    if (!doorbell_is_ready(doorbell))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    if (!timer_kind_is_valid(timer_kind))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_RANGE;
    doorbell->pending_timer_mask &= ~timer_kind;
    refresh_pending_sequence(doorbell);
    ++doorbell->timer_cancel_count;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

int ntasi_aic_native_doorbell_post_forward(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t logical_line)
{
    uint32_t slot;
    int status;

    if (!doorbell_is_ready(doorbell))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    if (logical_line == 0)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_RANGE;
    if (doorbell->forward_count >= NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_FULL;
    slot = doorbell->forward_tail;
    doorbell->forward_lines[slot] = logical_line;
    doorbell->forward_tail =
        (doorbell->forward_tail + 1) % NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY;
    ++doorbell->forward_count;
    status = publish_pending(doorbell);
    if (status != NTASI_AIC_NATIVE_DOORBELL_OK) {
        doorbell->forward_tail = slot;
        --doorbell->forward_count;
    }
    return status;
}

int ntasi_aic_native_doorbell_accept(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t raw_event,
    struct ntasi_aic_native_doorbell_token *token)
{
    if (!doorbell_is_ready(doorbell) || token == NULL)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_ARGUMENT;
    if (raw_event != doorbell->raw_event)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_EVENT;
    if (!doorbell->sw_pending || doorbell->masked || doorbell->active ||
        doorbell->accepted_count == UINT64_MAX)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;

    doorbell->sw_pending = false;
    doorbell->masked = true;
    ++doorbell->mask_set_count;
    ++doorbell->accepted_count;
    select_work(doorbell, &doorbell->active_token);
    doorbell->active = true;
    doorbell->eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_ACTIVE;
    doorbell->reassert_required = false;
    *token = doorbell->active_token;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

int ntasi_aic_native_doorbell_eoi_sw_clear(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    if (!token_matches(doorbell, token))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN;
    if (doorbell->eoi_stage != NTASI_AIC_NATIVE_DOORBELL_EOI_ACTIVE)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    doorbell->sw_pending = false;
    ++doorbell->sw_clear_count;
    doorbell->eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_SW_CLEARED;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

int ntasi_aic_native_doorbell_eoi_complete(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    if (!token_matches(doorbell, token))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN;
    if (doorbell->eoi_stage != NTASI_AIC_NATIVE_DOORBELL_EOI_SW_CLEARED)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    ++doorbell->completed_count;
    doorbell->eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_COMPLETED;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

int ntasi_aic_native_doorbell_eoi_check(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    if (!token_matches(doorbell, token))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN;
    if (doorbell->eoi_stage != NTASI_AIC_NATIVE_DOORBELL_EOI_COMPLETED)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    doorbell->reassert_required = reassert_is_needed(doorbell, token);
    doorbell->eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_CHECKED;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

int ntasi_aic_native_doorbell_eoi_reassert(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    if (!token_matches(doorbell, token))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN;
    if (doorbell->eoi_stage != NTASI_AIC_NATIVE_DOORBELL_EOI_CHECKED)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;

    /* Re-read at the write point too: explicit timer cancellation is allowed. */
    doorbell->reassert_required = reassert_is_needed(doorbell, token);
    if (doorbell->reassert_required) {
        doorbell->sw_pending = true;
        ++doorbell->sw_set_count;
    }
    doorbell->eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_REASSERTED;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}

int ntasi_aic_native_doorbell_eoi_unmask(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token)
{
    if (!token_matches(doorbell, token))
        return NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN;
    if (doorbell->eoi_stage != NTASI_AIC_NATIVE_DOORBELL_EOI_REASSERTED)
        return NTASI_AIC_NATIVE_DOORBELL_ERR_STATE;
    doorbell->masked = false;
    ++doorbell->mask_clear_count;
    doorbell->active = false;
    doorbell->reassert_required = false;
    doorbell->active_token = (struct ntasi_aic_native_doorbell_token){0};
    doorbell->eoi_stage = NTASI_AIC_NATIVE_DOORBELL_EOI_IDLE;
    return NTASI_AIC_NATIVE_DOORBELL_OK;
}
