/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_TDR_POLICY_H
#define AGXW_TDR_POLICY_H

#include <stdint.h>

enum agxw_tdr_reset_disposition {
    AGXW_TDR_RESET_CONTINUE_READY = 0,
    AGXW_TDR_RESET_PHYSICAL_STOP = 1,
};

enum agxw_tdr_restart_disposition {
    AGXW_TDR_RESTART_PUBLISH_READY = 0,
    AGXW_TDR_RESTART_RETRY_HALT = 1,
    /* CPU_CONTROL.RUN was cleared.  That is a no-DMA boundary, not a
     * firmware reset: the retained firmware PC, UAT handoff and RTKit state
     * cannot be republished as a fresh epoch. */
    AGXW_TDR_RESTART_FAIL_STOPPED = 2,
};

/* Host-side owners that can outlive the producer gate which admitted them.
 * Keep this mask portable so the kernel's bounded drain and its tests use one
 * definition; a physical ASC stop is not permission to free or republish any
 * of these owners while their host callback is still running. */
enum agxw_tdr_transient_owner {
    AGXW_TDR_OWNER_MAILBOX_WORK = 1u << 0,
    AGXW_TDR_OWNER_SUBMISSION_PUBLICATION = 1u << 1,
    AGXW_TDR_OWNER_COMPLETION_NOTIFICATION = 1u << 2,
    AGXW_TDR_OWNER_APPLICATION_COMPLETION = 1u << 3,
    AGXW_TDR_OWNER_LEGACY_SCHEDULER = 1u << 4,
    AGXW_TDR_OWNER_PREEMPT_NOTIFICATION = 1u << 5,
    AGXW_TDR_OWNER_COMPLETION_POLL_WORK = 1u << 6,
};

enum agxw_tdr_reset_disposition agxw_tdr_reset_disposition_make(
    uint32_t in_place_succeeded,
    uint32_t status_is_busy,
    uint32_t recovery_stage,
    uint32_t deferred_owners_stage);

enum agxw_tdr_restart_disposition agxw_tdr_restart_disposition_make(
    uint32_t in_place_ready,
    uint32_t physical_dma_stopped);

uint32_t agxw_tdr_transient_owner_mask_make(
    uint32_t mailbox_work,
    uint32_t completion_poll_work,
    uint32_t submission_publication,
    uint32_t completion_notification,
    uint32_t application_completion,
    uint32_t legacy_scheduler,
    uint32_t preempt_notification);

#endif /* AGXW_TDR_POLICY_H */
