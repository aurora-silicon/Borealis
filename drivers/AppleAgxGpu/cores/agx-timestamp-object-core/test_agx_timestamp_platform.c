/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_timestamp_platform.h"

#include <stdio.h>
#include <stdlib.h>

struct fake_platform {
    uint64_t dva;
    uint64_t range;
    uint32_t bo_handle;
    uint64_t bo_offset;
    unsigned int map_calls;
    unsigned int unmap_calls;
    unsigned int defer_close_calls;
    int32_t map_status;
    int32_t unmap_status;
    int mapped;
};

static unsigned int checks;

static void check(int condition, const char *message)
{
    ++checks;
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static int32_t fake_map(void *context, uint32_t bo_handle,
                        uint64_t bo_offset, uint64_t dva, uint64_t range)
{
    struct fake_platform *platform = context;

    ++platform->map_calls;
    if (platform->map_status != 0)
        return platform->map_status;
    check(platform->mapped == 0, "map cannot overwrite a live mapping");
    platform->bo_handle = bo_handle;
    platform->bo_offset = bo_offset;
    platform->dva = dva;
    platform->range = range;
    platform->mapped = 1;
    return 0;
}

static int32_t fake_unmap(void *context, uint64_t dva, uint64_t range)
{
    struct fake_platform *platform = context;

    ++platform->unmap_calls;
    if (platform->unmap_status != 0)
        return platform->unmap_status;
    check(platform->mapped == 1, "unmap requires live mapping");
    check(platform->dva == dva && platform->range == range,
          "unmap receives exact retained DVA identity");
    platform->mapped = 0;
    return 0;
}

static int32_t fake_defer_close(void *context, uint32_t bo_handle)
{
    struct fake_platform *platform = context;

    ++platform->defer_close_calls;
    check(platform->mapped == 1,
          "deferred close is marked while timestamp mapping is retained");
    check(platform->bo_handle == bo_handle,
          "deferred close receives exact retained BO");
    return 0;
}

static struct ntasi_agx_timestamp_platform_ops ops(
    struct fake_platform *platform)
{
    struct ntasi_agx_timestamp_platform_ops value = {
        platform, fake_map, fake_unmap, fake_defer_close
    };
    return value;
}

static struct ntasi_agx_timestamp_bind_request request(void)
{
    struct ntasi_agx_timestamp_bind_request value = {
        UINT64_C(0x1234), 7, 0, UINT64_C(0x10000),
        UINT64_C(0x4000), UINT64_C(0x8000)
    };
    return value;
}

static void test_bind_map_transaction(void)
{
    struct ntasi_agx_timestamp_table table;
    struct fake_platform platform = {0};
    struct ntasi_agx_timestamp_platform_ops platform_ops = ops(&platform);
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_bind_request req = request();
    struct ntasi_agx_timestamp_bo_references refs = {0};
    uint32_t handle = 99;

    ntasi_agx_timestamp_table_init(&table);
    platform.map_status = -71;
    check(ntasi_agx_timestamp_platform_bind(&table, &platform_ops, &req,
                                             &handle, &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_ERR_MAP,
          "bind reports platform map failure");
    check(result.platform_status == -71 && handle == 0 &&
              platform.map_calls == 1 && platform.mapped == 0,
          "failed map publishes no handle or mapping");
    check(ntasi_agx_timestamp_query_bo_references(&table, req.owner_id,
                                                   req.bo_handle, &refs) ==
              NTASI_AGX_TIMESTAMP_OK && refs.object_count == 0,
          "failed map aborts unpublished reservation");

    platform.map_status = 0;
    check(ntasi_agx_timestamp_platform_bind(&table, &platform_ops, &req,
                                             &handle, &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK && handle != 0,
          "successful map publishes object handle");
    check(platform.mapped == 1 && platform.bo_handle == req.bo_handle &&
              platform.bo_offset == req.offset &&
              platform.range == req.range,
          "map callback receives exact BO subrange");
}

static void test_unbind_retry_preserves_identity(void)
{
    struct ntasi_agx_timestamp_table table;
    struct fake_platform platform = {0};
    struct ntasi_agx_timestamp_platform_ops platform_ops = ops(&platform);
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_bind_request req = request();
    struct ntasi_agx_timestamp_bo_references refs = {0};
    uint64_t dva = 0;
    uint32_t handle = 0;

    ntasi_agx_timestamp_table_init(&table);
    check(ntasi_agx_timestamp_platform_bind(&table, &platform_ops, &req,
                                             &handle, &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK,
          "bind before unbind retry");
    check(ntasi_agx_timestamp_resolve(&table, req.owner_id, handle, 0,
                                       &dva) == NTASI_AGX_TIMESTAMP_OK,
          "resolve before unbind retry");

    platform.unmap_status = -83;
    check(ntasi_agx_timestamp_platform_unbind(&table, &platform_ops,
                                               req.owner_id, handle,
                                               &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_ERR_UNMAP,
          "unbind reports platform failure");
    check(result.platform_status == -83 && platform.mapped == 1,
          "failed unmap leaves platform mapping live");
    {
        uint64_t retry_dva = 0;
        check(ntasi_agx_timestamp_resolve(&table, req.owner_id, handle, 0,
                                           &retry_dva) ==
                  NTASI_AGX_TIMESTAMP_OK && retry_dva == dva,
              "failed unmap restores visible handle and exact DVA");
    }
    check(ntasi_agx_timestamp_query_bo_references(&table, req.owner_id,
                                                   req.bo_handle, &refs) ==
              NTASI_AGX_TIMESTAMP_OK && refs.object_count == 1 &&
              refs.mapped_bytes == req.range,
          "failed unmap preserves BO destroy gate");

    platform.unmap_status = 0;
    check(ntasi_agx_timestamp_platform_unbind(&table, &platform_ops,
                                               req.owner_id, handle,
                                               &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK && platform.mapped == 0,
          "retry unbind destroys mapping after successful unmap");
    check(ntasi_agx_timestamp_query_bo_references(&table, req.owner_id,
                                                   req.bo_handle, &refs) ==
              NTASI_AGX_TIMESTAMP_OK && refs.object_count == 0,
          "successful retry releases BO destroy gate");
}

static void test_final_release_retry(void)
{
    struct ntasi_agx_timestamp_table table;
    struct fake_platform platform = {0};
    struct ntasi_agx_timestamp_platform_ops platform_ops = ops(&platform);
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_bind_request req = request();
    struct ntasi_agx_timestamp_reference first = {0};
    struct ntasi_agx_timestamp_reference final = {0};
    struct ntasi_agx_timestamp_bo_references refs = {0};
    uint32_t handle = 0;

    ntasi_agx_timestamp_table_init(&table);
    check(ntasi_agx_timestamp_platform_bind(&table, &platform_ops, &req,
                                             &handle, &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK,
          "bind before retained release");
    check(ntasi_agx_timestamp_retain(&table, req.owner_id, handle, &first) ==
              NTASI_AGX_TIMESTAMP_OK &&
              ntasi_agx_timestamp_retain(&table, req.owner_id, handle,
                                          &final) ==
                  NTASI_AGX_TIMESTAMP_OK,
          "retain two submission references");
    check(ntasi_agx_timestamp_platform_unbind(&table, &platform_ops,
                                               req.owner_id, handle,
                                               &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK && platform.unmap_calls == 0,
          "unbind hides retained mapping without early unmap");
    check(ntasi_agx_timestamp_platform_release(&table, &platform_ops, &first,
                                                &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK && first.active == 0 &&
              platform.unmap_calls == 0,
          "nonfinal release keeps mapping");

    platform.unmap_status = -94;
    check(ntasi_agx_timestamp_platform_release(&table, &platform_ops, &final,
                                                &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_ERR_UNMAP,
          "final release reports UAT unmap failure");
    check(final.active == 1 && platform.mapped == 1 &&
              result.platform_status == -94,
          "failed final release preserves retry reference and mapping");
    check(ntasi_agx_timestamp_query_bo_references(&table, req.owner_id,
                                                   req.bo_handle, &refs) ==
              NTASI_AGX_TIMESTAMP_OK && refs.object_count == 1 &&
              refs.retained_reference_count == 1,
          "failed final unmap keeps BO pinned");

    platform.unmap_status = 0;
    check(ntasi_agx_timestamp_platform_release(&table, &platform_ops, &final,
                                                &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK && final.active == 0 &&
              platform.mapped == 0,
          "final release retry unmaps then consumes reference");
    check(ntasi_agx_timestamp_query_bo_references(&table, req.owner_id,
                                                   req.bo_handle, &refs) ==
              NTASI_AGX_TIMESTAMP_OK && refs.object_count == 0,
          "successful final retry permits BO destruction");
}

static void test_close_handoff_is_serialized(void)
{
    struct ntasi_agx_timestamp_table table;
    struct fake_platform platform = {0};
    struct ntasi_agx_timestamp_platform_ops platform_ops = ops(&platform);
    struct ntasi_agx_timestamp_platform_result result = {0};
    struct ntasi_agx_timestamp_bind_request req = request();
    struct ntasi_agx_timestamp_reference reference = {0};
    uint32_t deferred = 0;
    uint32_t handle = 0;

    ntasi_agx_timestamp_table_init(&table);
    check(ntasi_agx_timestamp_platform_bind(&table, &platform_ops, &req,
                                             &handle, &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK &&
              ntasi_agx_timestamp_retain(&table, req.owner_id, handle,
                                          &reference) ==
                  NTASI_AGX_TIMESTAMP_OK &&
              ntasi_agx_timestamp_platform_unbind(
                  &table, &platform_ops, req.owner_id, handle, &result) ==
                  NTASI_AGX_TIMESTAMP_PLATFORM_OK,
          "prepare hidden mapping for close handoff");
    check(ntasi_agx_timestamp_platform_prepare_bo_close(
              &table, &platform_ops, req.owner_id, req.bo_handle,
              &deferred, &result) == NTASI_AGX_TIMESTAMP_PLATFORM_OK &&
              deferred == 1 && platform.defer_close_calls == 1,
          "referenced BO is marked deferred inside serialized decision");
    check(ntasi_agx_timestamp_platform_release(&table, &platform_ops,
                                                &reference, &result) ==
              NTASI_AGX_TIMESTAMP_PLATFORM_OK,
          "final release follows completed deferred-close handoff");

    deferred = 1;
    check(ntasi_agx_timestamp_platform_prepare_bo_close(
              &table, &platform_ops, req.owner_id, req.bo_handle,
              &deferred, &result) == NTASI_AGX_TIMESTAMP_PLATFORM_OK &&
              deferred == 0 && platform.defer_close_calls == 1,
          "release-first ordering closes directly without late defer mark");
}

int main(void)
{
    test_bind_map_transaction();
    test_unbind_retry_preserves_identity();
    test_final_release_retry();
    test_close_handoff_is_serialized();
    printf("agx_timestamp_platform: %u checks passed\n", checks);
    return 0;
}
