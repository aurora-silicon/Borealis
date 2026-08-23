/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_arm.h"

#include <string.h>

#define NTASI_AGX_ARM_TX_PREPARED 1u

_Static_assert((int)NTASI_AGX_QUEUE_SYNC_BINARY ==
                   (int)NTASI_KMD_SYNCOBJ_BINARY,
               "binary sync kind drift");
_Static_assert((int)NTASI_AGX_QUEUE_SYNC_TIMELINE ==
                   (int)NTASI_KMD_SYNCOBJ_TIMELINE,
               "timeline sync kind drift");

int ntasi_agx_submission_arm_prepare(
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_kmd_syncobj_store *syncs, uint64_t token,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t output_count,
    struct ntasi_agx_submission_arm_transaction *transaction)
{
    uint32_t i;
    int rc;

    if (queues == NULL || syncs == NULL || transaction == NULL || token == 0 ||
        output_count > NTASI_AGX_QUEUE_MAX_OUT_SYNCS ||
        (output_count != 0 && outputs == NULL))
        return NTASI_AGX_SUBMISSION_ARM_ERR_ARGUMENT;
    memset(transaction, 0, sizeof(*transaction));
    transaction->token = token;
    transaction->output_count = output_count;
    for (i = 0; i < output_count; i++) {
        transaction->queue_outputs[i].kind = (uint32_t)outputs[i].kind;
        transaction->queue_outputs[i].handle = outputs[i].handle;
        transaction->queue_outputs[i].point = outputs[i].point;
    }
    rc = ntasi_agx_queue_validate_prepared_outputs(
        queues, token, transaction->queue_outputs, output_count);
    if (rc != NTASI_AGX_QUEUE_OK)
        goto queue_fail;
    if (output_count != 0) {
        rc = ntasi_kmd_syncobj_output_prepare(
            syncs, outputs, output_count, &transaction->sync);
        if (rc != NTASI_KMD_SYNCOBJ_OK)
            goto sync_fail;
    }
    transaction->state = NTASI_AGX_ARM_TX_PREPARED;
    return NTASI_AGX_SUBMISSION_ARM_OK;

sync_fail:
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_SUBMISSION_ARM_ERR_SYNC;
queue_fail:
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_SUBMISSION_ARM_ERR_QUEUE;
}

int ntasi_agx_submission_arm_apply(
    struct ntasi_agx_queue_store *queues,
    struct ntasi_kmd_syncobj_store *syncs,
    struct ntasi_agx_submission_arm_transaction *transaction)
{
    int rc;

    if (queues == NULL || syncs == NULL || transaction == NULL ||
        transaction->state != NTASI_AGX_ARM_TX_PREPARED)
        return NTASI_AGX_SUBMISSION_ARM_ERR_STATE;
    if (transaction->output_count != 0) {
        rc = ntasi_kmd_syncobj_output_apply(syncs, &transaction->sync);
        if (rc != NTASI_KMD_SYNCOBJ_OK)
            return NTASI_AGX_SUBMISSION_ARM_ERR_SYNC;
    }
    rc = ntasi_agx_queue_validate_prepared_outputs(
        queues, transaction->token, transaction->queue_outputs,
        transaction->output_count);
    if (rc == NTASI_AGX_QUEUE_OK)
        rc = ntasi_agx_queue_arm(queues, transaction->token);
    if (rc != NTASI_AGX_QUEUE_OK) {
        if (transaction->output_count != 0 &&
            ntasi_kmd_syncobj_output_rollback(syncs, &transaction->sync) !=
                NTASI_KMD_SYNCOBJ_OK)
            return NTASI_AGX_SUBMISSION_ARM_ERR_ROLLBACK;
        return NTASI_AGX_SUBMISSION_ARM_ERR_QUEUE;
    }
    if (transaction->output_count != 0 &&
        ntasi_kmd_syncobj_output_commit(&transaction->sync) !=
            NTASI_KMD_SYNCOBJ_OK)
        return NTASI_AGX_SUBMISSION_ARM_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_SUBMISSION_ARM_OK;
}

int ntasi_agx_submission_arm_abort(
    struct ntasi_agx_submission_arm_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_ARM_TX_PREPARED)
        return NTASI_AGX_SUBMISSION_ARM_ERR_STATE;
    if (transaction->output_count != 0 &&
        ntasi_kmd_syncobj_output_abort(&transaction->sync) !=
            NTASI_KMD_SYNCOBJ_OK)
        return NTASI_AGX_SUBMISSION_ARM_ERR_STATE;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_AGX_SUBMISSION_ARM_OK;
}
