/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_timestamp_platform.h"

#include <stddef.h>

static void result_init(struct ntasi_agx_timestamp_platform_result *result)
{
    result->core_status = NTASI_AGX_TIMESTAMP_OK;
    result->platform_status = 0;
}

static int core_failure(struct ntasi_agx_timestamp_platform_result *result,
                        int status)
{
    result->core_status = status;
    return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_CORE;
}

int ntasi_agx_timestamp_platform_bind(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    const struct ntasi_agx_timestamp_bind_request *request,
    uint32_t *object_handle,
    struct ntasi_agx_timestamp_platform_result *result)
{
    struct ntasi_agx_timestamp_bind_transaction transaction = {0};
    int32_t platform_status;
    int status;

    if (table == NULL || ops == NULL || ops->map == NULL ||
        ops->unmap == NULL || request == NULL || object_handle == NULL ||
        result == NULL)
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ARGUMENT;
    result_init(result);
    *object_handle = 0;

    status = ntasi_agx_timestamp_bind_prepare(table, request, &transaction);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return core_failure(result, status);

    platform_status = ops->map(ops->context, request->bo_handle,
                               request->offset, transaction.dva,
                               transaction.range);
    if (platform_status != 0) {
        result->platform_status = platform_status;
        status = ntasi_agx_timestamp_bind_abort(table, &transaction);
        if (status != NTASI_AGX_TIMESTAMP_OK) {
            result->core_status = status;
            return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK;
        }
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_MAP;
    }

    status = ntasi_agx_timestamp_bind_commit(table, &transaction,
                                              object_handle);
    if (status == NTASI_AGX_TIMESTAMP_OK)
        return NTASI_AGX_TIMESTAMP_PLATFORM_OK;

    /* A commit failure is unreachable under the required serialization, but
     * the platform mapping is already real. Undo it before releasing the DVA
     * reservation. If that unmap fails, leave PREPARED identity in the table
     * so owner cleanup can see rather than silently forget the live mapping. */
    result->core_status = status;
    platform_status = ops->unmap(ops->context, transaction.dva,
                                 transaction.range);
    if (platform_status != 0) {
        result->platform_status = platform_status;
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK;
    }
    status = ntasi_agx_timestamp_bind_abort(table, &transaction);
    if (status != NTASI_AGX_TIMESTAMP_OK) {
        result->core_status = status;
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK;
    }
    return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_CORE;
}

int ntasi_agx_timestamp_platform_unbind(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    uint64_t owner_id,
    uint32_t object_handle,
    struct ntasi_agx_timestamp_platform_result *result)
{
    struct ntasi_agx_timestamp_unbind_transaction transaction = {0};
    int32_t platform_status;
    int status;

    if (table == NULL || ops == NULL || ops->unmap == NULL || result == NULL)
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ARGUMENT;
    result_init(result);

    status = ntasi_agx_timestamp_unbind_prepare(table, owner_id,
                                                object_handle, &transaction);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return core_failure(result, status);
    if (transaction.requires_uat_unmap != 0) {
        platform_status = ops->unmap(ops->context, transaction.dva,
                                     transaction.range);
        if (platform_status != 0) {
            result->platform_status = platform_status;
            status = ntasi_agx_timestamp_unbind_abort(table, &transaction);
            if (status != NTASI_AGX_TIMESTAMP_OK) {
                result->core_status = status;
                return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK;
            }
            return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_UNMAP;
        }
    }
    status = ntasi_agx_timestamp_unbind_commit(table, &transaction);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return core_failure(result, status);
    return NTASI_AGX_TIMESTAMP_PLATFORM_OK;
}

int ntasi_agx_timestamp_platform_release(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    struct ntasi_agx_timestamp_reference *reference,
    struct ntasi_agx_timestamp_platform_result *result)
{
    struct ntasi_agx_timestamp_release_transaction transaction = {0};
    int32_t platform_status;
    int status;

    if (table == NULL || ops == NULL || ops->unmap == NULL ||
        reference == NULL || result == NULL)
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ARGUMENT;
    result_init(result);

    status = ntasi_agx_timestamp_release(table, reference);
    if (status == NTASI_AGX_TIMESTAMP_OK)
        return NTASI_AGX_TIMESTAMP_PLATFORM_OK;
    if (status != NTASI_AGX_TIMESTAMP_ERR_STATE)
        return core_failure(result, status);

    status = ntasi_agx_timestamp_final_release_prepare(table, reference,
                                                        &transaction);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return core_failure(result, status);
    platform_status = ops->unmap(ops->context, transaction.dva,
                                 transaction.range);
    if (platform_status != 0) {
        result->platform_status = platform_status;
        status = ntasi_agx_timestamp_final_release_abort(table,
                                                          &transaction);
        if (status != NTASI_AGX_TIMESTAMP_OK) {
            result->core_status = status;
            return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK;
        }
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_UNMAP;
    }
    status = ntasi_agx_timestamp_final_release_commit(table, &transaction,
                                                       reference);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return core_failure(result, status);
    return NTASI_AGX_TIMESTAMP_PLATFORM_OK;
}

int ntasi_agx_timestamp_platform_prepare_bo_close(
    const struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    uint64_t owner_id,
    uint32_t bo_handle,
    uint32_t *deferred,
    struct ntasi_agx_timestamp_platform_result *result)
{
    struct ntasi_agx_timestamp_bo_references references = {0};
    int32_t platform_status;
    int status;

    if (table == NULL || ops == NULL || ops->defer_close == NULL ||
        deferred == NULL || result == NULL)
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ARGUMENT;
    result_init(result);
    *deferred = 0;
    status = ntasi_agx_timestamp_query_bo_references(
        table, owner_id, bo_handle, &references);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return core_failure(result, status);
    if (references.object_count == 0)
        return NTASI_AGX_TIMESTAMP_PLATFORM_OK;

    platform_status = ops->defer_close(ops->context, bo_handle);
    if (platform_status != 0) {
        result->platform_status = platform_status;
        return NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK;
    }
    *deferred = 1;
    return NTASI_AGX_TIMESTAMP_PLATFORM_OK;
}
