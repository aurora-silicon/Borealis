/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxw_tdr_policy.h"

enum agxw_tdr_reset_disposition agxw_tdr_reset_disposition_make(
    uint32_t in_place_succeeded,
    uint32_t status_is_busy,
    uint32_t recovery_stage,
    uint32_t deferred_owners_stage)
{
    if (in_place_succeeded != 0u)
        return AGXW_TDR_RESET_CONTINUE_READY;
    /* Owner-held busy still requires the proven physical ASC STOP before the
     * reset DDI may return success. DEFER_OWNERS describes only the later
     * logical abandonment, never the no-DMA disposition of Reset itself. */
    (void)status_is_busy;
    (void)recovery_stage;
    (void)deferred_owners_stage;
    return AGXW_TDR_RESET_PHYSICAL_STOP;
}

enum agxw_tdr_restart_disposition agxw_tdr_restart_disposition_make(
    uint32_t in_place_ready,
    uint32_t physical_dma_stopped)
{
    /* A physical STOP is irreversible without a real firmware reload/reset
     * contract.  Give it priority over a stale ready bit so Restart can never
     * resume or republish an epoch after CPU_CONTROL.RUN was cleared. */
    if (physical_dma_stopped != 0u)
        return AGXW_TDR_RESTART_FAIL_STOPPED;
    if (in_place_ready != 0u)
        return AGXW_TDR_RESTART_PUBLISH_READY;
    return AGXW_TDR_RESTART_RETRY_HALT;
}

uint32_t agxw_tdr_transient_owner_mask_make(
    uint32_t mailbox_work,
    uint32_t completion_poll_work,
    uint32_t submission_publication,
    uint32_t completion_notification,
    uint32_t application_completion,
    uint32_t legacy_scheduler,
    uint32_t preempt_notification)
{
    uint32_t mask = 0u;

    if (mailbox_work != 0u)
        mask |= AGXW_TDR_OWNER_MAILBOX_WORK;
    if (completion_poll_work != 0u)
        mask |= AGXW_TDR_OWNER_COMPLETION_POLL_WORK;
    if (submission_publication != 0u)
        mask |= AGXW_TDR_OWNER_SUBMISSION_PUBLICATION;
    if (completion_notification != 0u)
        mask |= AGXW_TDR_OWNER_COMPLETION_NOTIFICATION;
    if (application_completion != 0u)
        mask |= AGXW_TDR_OWNER_APPLICATION_COMPLETION;
    if (legacy_scheduler != 0u)
        mask |= AGXW_TDR_OWNER_LEGACY_SCHEDULER;
    if (preempt_notification != 0u)
        mask |= AGXW_TDR_OWNER_PREEMPT_NOTIFICATION;
    return mask;
}
