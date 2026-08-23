/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_ARM_H
#define NTASI_AGX_SUBMISSION_ARM_H

/* Cross-store, externally locked output-materialization -> queue-arm seam. */

#include "agx_queue.h"
#include "../kmd-syncobj-core/kmd_syncobj.h"

#include <stdint.h>

enum ntasi_agx_submission_arm_status {
    NTASI_AGX_SUBMISSION_ARM_OK = 0,
    NTASI_AGX_SUBMISSION_ARM_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_ARM_ERR_QUEUE = -2,
    NTASI_AGX_SUBMISSION_ARM_ERR_SYNC = -3,
    NTASI_AGX_SUBMISSION_ARM_ERR_ROLLBACK = -4,
    NTASI_AGX_SUBMISSION_ARM_ERR_STATE = -5,
};

/* Pool-sized scratch retained between prepare and apply. */
struct ntasi_agx_submission_arm_transaction {
    struct ntasi_kmd_syncobj_output_transaction sync;
    struct ntasi_agx_queue_sync
        queue_outputs[NTASI_AGX_QUEUE_MAX_OUT_SYNCS];
    uint64_t token;
    uint32_t output_count;
    uint8_t state;
};

int ntasi_agx_submission_arm_prepare(
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_kmd_syncobj_store *syncs, uint64_t token,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t output_count,
    struct ntasi_agx_submission_arm_transaction *transaction);
int ntasi_agx_submission_arm_apply(
    struct ntasi_agx_queue_store *queues,
    struct ntasi_kmd_syncobj_store *syncs,
    struct ntasi_agx_submission_arm_transaction *transaction);
int ntasi_agx_submission_arm_abort(
    struct ntasi_agx_submission_arm_transaction *transaction);

#endif /* NTASI_AGX_SUBMISSION_ARM_H */
