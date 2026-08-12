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
    AGXW_TDR_RESTART_RETAINED_STOPPED = 2,
};

enum agxw_tdr_reset_disposition agxw_tdr_reset_disposition_make(
    uint32_t in_place_succeeded,
    uint32_t status_is_busy,
    uint32_t recovery_stage,
    uint32_t deferred_owners_stage);

enum agxw_tdr_restart_disposition agxw_tdr_restart_disposition_make(
    uint32_t in_place_ready,
    uint32_t physical_dma_stopped);

#endif /* AGXW_TDR_POLICY_H */
