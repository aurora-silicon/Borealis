/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_TIMESTAMP_PLATFORM_H
#define NTASI_AGX_TIMESTAMP_PLATFORM_H

#include "agx_timestamp_object.h"

#include <stdint.h>

enum ntasi_agx_timestamp_platform_status {
    NTASI_AGX_TIMESTAMP_PLATFORM_OK = 0,
    NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ARGUMENT = -1,
    NTASI_AGX_TIMESTAMP_PLATFORM_ERR_CORE = -2,
    NTASI_AGX_TIMESTAMP_PLATFORM_ERR_MAP = -3,
    NTASI_AGX_TIMESTAMP_PLATFORM_ERR_UNMAP = -4,
    NTASI_AGX_TIMESTAMP_PLATFORM_ERR_ROLLBACK = -5,
};

typedef int32_t (*ntasi_agx_timestamp_platform_map_fn)(
    void *context,
    uint32_t bo_handle,
    uint64_t bo_offset,
    uint64_t dva,
    uint64_t range);
typedef int32_t (*ntasi_agx_timestamp_platform_unmap_fn)(
    void *context,
    uint64_t dva,
    uint64_t range);
typedef int32_t (*ntasi_agx_timestamp_platform_defer_close_fn)(
    void *context,
    uint32_t bo_handle);

struct ntasi_agx_timestamp_platform_ops {
    void *context;
    ntasi_agx_timestamp_platform_map_fn map;
    ntasi_agx_timestamp_platform_unmap_fn unmap;
    ntasi_agx_timestamp_platform_defer_close_fn defer_close;
};

struct ntasi_agx_timestamp_platform_result {
    int core_status;
    int32_t platform_status;
};

/* The caller serializes the table and every callback. A platform callback
 * returns zero on success and an opaque platform status otherwise. */
int ntasi_agx_timestamp_platform_bind(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    const struct ntasi_agx_timestamp_bind_request *request,
    uint32_t *object_handle,
    struct ntasi_agx_timestamp_platform_result *result);

int ntasi_agx_timestamp_platform_unbind(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    uint64_t owner_id,
    uint32_t object_handle,
    struct ntasi_agx_timestamp_platform_result *result);

/* Releases one retained submission reference. The final hidden reference
 * owns the exact UAT unmap; an unmap failure aborts the teardown transaction
 * and leaves the caller's reference active for a later retry. */
int ntasi_agx_timestamp_platform_release(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    struct ntasi_agx_timestamp_reference *reference,
    struct ntasi_agx_timestamp_platform_result *result);

/* Must be called while holding the same serialization used by release. If the
 * BO is referenced, defer_close runs before that serialization is dropped;
 * therefore the final release either observes deferred close or finishes
 * first and makes this query return unreferenced. */
int ntasi_agx_timestamp_platform_prepare_bo_close(
    const struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_platform_ops *ops,
    uint64_t owner_id,
    uint32_t bo_handle,
    uint32_t *deferred,
    struct ntasi_agx_timestamp_platform_result *result);

#endif /* NTASI_AGX_TIMESTAMP_PLATFORM_H */
