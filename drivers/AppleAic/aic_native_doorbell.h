/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_NATIVE_DOORBELL_H
#define NTASI_AIC_NATIVE_DOORBELL_H

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY UINT32_C(16)
#define NTASI_AIC_NATIVE_DOORBELL_IPI_CLASS_COUNT UINT32_C(32)
#define NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS UINT32_C(1)
#define NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT UINT32_C(2)
#define NTASI_AIC_NATIVE_DOORBELL_TIMER_MASK \
    (NTASI_AIC_NATIVE_DOORBELL_TIMER_PHYS | \
     NTASI_AIC_NATIVE_DOORBELL_TIMER_VIRT)
#define NTASI_AIC_NATIVE_DOORBELL_EVENT_TYPE_HW UINT32_C(1)
#define NTASI_AIC_NATIVE_DOORBELL_EVENT_TYPE_SHIFT UINT32_C(16)
#define NTASI_AIC_NATIVE_DOORBELL_EVENT_NUM_MASK UINT32_C(0xffff)
#define NTASI_AIC_NATIVE_DOORBELL_LOGICAL_IPI_BASE UINT32_C(0x80000000)

enum ntasi_aic_native_doorbell_status {
    NTASI_AIC_NATIVE_DOORBELL_OK = 0,
    NTASI_AIC_NATIVE_DOORBELL_ERR_ARGUMENT = -1,
    NTASI_AIC_NATIVE_DOORBELL_ERR_STATE = -2,
    NTASI_AIC_NATIVE_DOORBELL_ERR_EVENT = -3,
    NTASI_AIC_NATIVE_DOORBELL_ERR_TOKEN = -4,
    NTASI_AIC_NATIVE_DOORBELL_ERR_FULL = -5,
    NTASI_AIC_NATIVE_DOORBELL_ERR_RANGE = -6,
};

enum ntasi_aic_native_doorbell_work_kind {
    NTASI_AIC_NATIVE_DOORBELL_WORK_SPURIOUS = 0,
    NTASI_AIC_NATIVE_DOORBELL_WORK_IPI,
    NTASI_AIC_NATIVE_DOORBELL_WORK_TIMER_PHYS,
    NTASI_AIC_NATIVE_DOORBELL_WORK_TIMER_VIRT,
    NTASI_AIC_NATIVE_DOORBELL_WORK_FORWARD,
};

enum ntasi_aic_native_doorbell_eoi_stage {
    NTASI_AIC_NATIVE_DOORBELL_EOI_IDLE = 0,
    NTASI_AIC_NATIVE_DOORBELL_EOI_ACTIVE,
    NTASI_AIC_NATIVE_DOORBELL_EOI_SW_CLEARED,
    NTASI_AIC_NATIVE_DOORBELL_EOI_COMPLETED,
    NTASI_AIC_NATIVE_DOORBELL_EOI_CHECKED,
    NTASI_AIC_NATIVE_DOORBELL_EOI_REASSERTED,
};

/*
 * This is deliberately a compound token. raw_event is the opaque physical
 * AIC EVENT value that must be acknowledged/cleared; logical_line and
 * ipi_class identify the work the Windows-facing callback consumed. The two
 * namespaces must never be reconstructed from one another during EOI.
 */
struct ntasi_aic_native_doorbell_token {
    uint32_t raw_event;
    enum ntasi_aic_native_doorbell_work_kind kind;
    uint32_t logical_line;
    uint32_t ipi_class;
    uint64_t post_seq;
    uint64_t transaction_id;
    bool valid;
};

struct ntasi_aic_native_doorbell {
    bool initialized;
    uint32_t private_irq;
    uint32_t raw_event;

    uint32_t pending_ipi_mask;
    uint32_t pending_timer_mask;
    uint32_t forward_lines[NTASI_AIC_NATIVE_DOORBELL_FORWARD_CAPACITY];
    uint32_t forward_head;
    uint32_t forward_tail;
    uint32_t forward_count;
    uint64_t post_seq;
    /* Latest publication still represented by pending work; zero means none. */
    uint64_t pending_seq;

    bool sw_pending;
    bool masked;
    bool active;
    bool reassert_required;
    enum ntasi_aic_native_doorbell_eoi_stage eoi_stage;
    struct ntasi_aic_native_doorbell_token active_token;

    uint64_t sw_set_count;
    uint64_t sw_clear_count;
    uint64_t mask_set_count;
    uint64_t mask_clear_count;
    uint64_t accepted_count;
    uint64_t completed_count;
    uint64_t timer_cancel_count;
};

int ntasi_aic_native_doorbell_init(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t private_irq);
bool ntasi_aic_native_doorbell_has_work(
    const struct ntasi_aic_native_doorbell *doorbell);
bool ntasi_aic_native_doorbell_invariant(
    const struct ntasi_aic_native_doorbell *doorbell);

int ntasi_aic_native_doorbell_post_ipi(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t ipi_class);
int ntasi_aic_native_doorbell_post_timer(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t timer_kind);
int ntasi_aic_native_doorbell_cancel_timer(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t timer_kind);
int ntasi_aic_native_doorbell_post_forward(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t logical_line);

/* The raw EVENT must be the exact private type-1 physical token. */
int ntasi_aic_native_doorbell_accept(
    struct ntasi_aic_native_doorbell *doorbell, uint32_t raw_event,
    struct ntasi_aic_native_doorbell_token *token);

/*
 * The EOI is intentionally split into architectural ordering points:
 *
 *   EVENT/producer transaction -> SW_CLEAR -> logical completion -> acquire
 *   sequence/queues -> SW_SET if required -> MASK_CLEAR.
 *
 * Tests can put a producer between every pair without needing MMIO or a
 * thread scheduler, which makes lost-wakeup races exhaustive and repeatable.
 */
int ntasi_aic_native_doorbell_eoi_sw_clear(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token);
int ntasi_aic_native_doorbell_eoi_complete(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token);
int ntasi_aic_native_doorbell_eoi_check(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token);
int ntasi_aic_native_doorbell_eoi_reassert(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token);
int ntasi_aic_native_doorbell_eoi_unmask(
    struct ntasi_aic_native_doorbell *doorbell,
    const struct ntasi_aic_native_doorbell_token *token);

#endif
