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
    if (in_place_ready != 0u)
        return AGXW_TDR_RESTART_PUBLISH_READY;
    if (physical_dma_stopped != 0u)
        return AGXW_TDR_RESTART_RETAINED_STOPPED;
    return AGXW_TDR_RESTART_RETRY_HALT;
}
