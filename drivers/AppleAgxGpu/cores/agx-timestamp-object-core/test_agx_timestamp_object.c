/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_timestamp_object.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned int checks;

static void check(int condition, const char *message)
{
    ++checks;
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static struct ntasi_agx_timestamp_bind_request request(uint64_t owner,
                                                        uint32_t bo,
                                                        uint64_t size)
{
    struct ntasi_agx_timestamp_bind_request value = {
        owner, bo, 0, size, 0, size
    };
    return value;
}

static uint32_t bind_object(struct ntasi_agx_timestamp_table *table,
                            struct ntasi_agx_timestamp_bind_request request_value,
                            uint64_t *dva)
{
    struct ntasi_agx_timestamp_bind_transaction transaction = {0};
    uint32_t handle = 0;

    check(ntasi_agx_timestamp_bind_prepare(table, &request_value,
                                            &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "bind prepare");
    if (dva != NULL)
        *dva = transaction.dva;
    check(ntasi_agx_timestamp_bind_commit(table, &transaction, &handle) ==
              NTASI_AGX_TIMESTAMP_OK,
          "bind commit");
    check(handle != 0, "bind returns nonzero handle");
    return handle;
}

static void unbind_object(struct ntasi_agx_timestamp_table *table,
                          uint64_t owner_id,
                          uint32_t object_handle,
                          uint32_t requires_uat_unmap)
{
    struct ntasi_agx_timestamp_unbind_transaction transaction = {0};

    check(ntasi_agx_timestamp_unbind_prepare(table, owner_id, object_handle,
                                              &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "unbind prepare");
    check(transaction.requires_uat_unmap == requires_uat_unmap,
          "unbind transaction reports exact UAT-unmap ownership");
    check(ntasi_agx_timestamp_unbind_commit(table, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "unbind commit after simulated successful platform operation");
}

static void final_release(struct ntasi_agx_timestamp_table *table,
                          struct ntasi_agx_timestamp_reference *reference)
{
    struct ntasi_agx_timestamp_release_transaction transaction = {0};

    check(ntasi_agx_timestamp_final_release_prepare(table, reference,
                                                     &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "final release prepare");
    check(ntasi_agx_timestamp_final_release_commit(table, &transaction,
                                                    reference) ==
              NTASI_AGX_TIMESTAMP_OK,
          "final release commit after simulated successful UAT unmap");
}

static void test_constants_and_null(void)
{
    struct ntasi_agx_timestamp_table table;
    uint64_t dva = UINT64_MAX;

    check(NTASI_AGX_TIMESTAMP_DVA_END - NTASI_AGX_TIMESTAMP_DVA_BASE ==
              UINT64_C(0x4000000),
          "exact 64 MiB context-0 timestamp window");
    check(NTASI_AGX_TIMESTAMP_ALIGNMENT == UINT64_C(0x4000),
          "exact 16 KiB alignment");
    ntasi_agx_timestamp_table_init(&table);
    check(table.next_transaction_id == 1, "table initialized");
    check(ntasi_agx_timestamp_resolve(&table, 0, 0, UINT64_MAX, &dva) ==
              NTASI_AGX_TIMESTAMP_OK &&
              dva == 0,
          "null timestamp handle resolves to zero regardless offset");
}

static void test_transaction_visibility_and_abort(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_bind_request req =
        request(UINT64_C(0x1111), 7, UINT64_C(0x8000));
    struct ntasi_agx_timestamp_bind_transaction transaction = {0};
    struct ntasi_agx_timestamp_bind_transaction copy;
    uint32_t aborted_handle;
    uint64_t dva = UINT64_MAX;
    uint32_t handle = UINT32_MAX;

    ntasi_agx_timestamp_table_init(&table);
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "prepare succeeds");
    copy = transaction;
    aborted_handle = transaction.object_handle;
    check(transaction.dva == NTASI_AGX_TIMESTAMP_DVA_BASE,
          "first allocation at window base");
    check(ntasi_agx_timestamp_resolve(&table, req.owner_id,
                                       transaction.object_handle, 0, &dva) ==
              NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE &&
              dva == UINT64_MAX,
          "prepared object is not visible");
    check(ntasi_agx_timestamp_bind_abort(&table, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "abort prepared bind");
    check(ntasi_agx_timestamp_bind_abort(&table, &copy) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "copied transaction cannot abort twice");
    check(ntasi_agx_timestamp_bind_commit(&table, &copy, &handle) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE &&
              handle == UINT32_MAX,
          "aborted transaction cannot commit");

    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "prepare after abort");
    copy = transaction;
    check(ntasi_agx_timestamp_bind_commit(&table, &transaction, &handle) ==
              NTASI_AGX_TIMESTAMP_OK,
          "commit prepared bind");
    check(handle != aborted_handle,
          "aborted object handle generation is not reused");
    check(ntasi_agx_timestamp_bind_commit(&table, &copy, &handle) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "copied transaction cannot commit twice");
}

static void test_validation_and_overflow(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_bind_transaction transaction;
    struct ntasi_agx_timestamp_bind_request req;

    ntasi_agx_timestamp_table_init(&table);
    req = request(1, 1, UINT64_C(0x4000));
    req.offset = 1;
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_ALIGNMENT,
          "unaligned BO offset rejected");
    req = request(1, 1, UINT64_C(0x4001));
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_ALIGNMENT,
          "unaligned range rejected");
    req = request(1, 1, UINT64_C(0x4000));
    req.offset = UINT64_MAX - UINT64_C(0x3fff);
    req.bo_size = UINT64_MAX;
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_OVERFLOW,
          "BO offset plus range overflow rejected");
    req = request(1, 1, UINT64_C(0x8000));
    req.bo_size = UINT64_C(0x4000);
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_RANGE,
          "mapping beyond BO rejected");
    req = request(1, 1, UINT64_C(0x4004000));
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_ADDRESS_SPACE,
          "mapping larger than exact window rejected");
    req = request(0, 1, UINT64_C(0x4000));
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_ARGUMENT,
          "zero owner rejected");
    req = request(1, 0, UINT64_C(0x4000));
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_ARGUMENT,
          "zero BO handle rejected");
}

static void test_best_fit_holes(void)
{
    struct ntasi_agx_timestamp_table table;
    uint32_t handles[5];
    uint64_t dvas[5];
    uint64_t large_hole_dva;
    uint64_t exact_hole_dva;

    ntasi_agx_timestamp_table_init(&table);
    handles[0] = bind_object(&table, request(1, 1, UINT64_C(0x4000)),
                             &dvas[0]);
    handles[1] = bind_object(&table, request(1, 2, UINT64_C(0xc000)),
                             &dvas[1]);
    handles[2] = bind_object(&table, request(1, 3, UINT64_C(0x4000)),
                             &dvas[2]);
    handles[3] = bind_object(&table, request(1, 4, UINT64_C(0x8000)),
                             &dvas[3]);
    handles[4] = bind_object(&table, request(1, 5, UINT64_C(0x4000)),
                             &dvas[4]);
    check(dvas[1] == dvas[0] + UINT64_C(0x4000) &&
              dvas[3] == dvas[2] + UINT64_C(0x4000),
          "initial mappings are contiguous with no guard pages");
    unbind_object(&table, 1, handles[1], 1);
    large_hole_dva = dvas[1];
    unbind_object(&table, 1, handles[3], 1);
    exact_hole_dva = dvas[3];
    handles[1] = bind_object(&table, request(1, 6, UINT64_C(0x8000)),
                             &dvas[1]);
    check(dvas[1] == exact_hole_dva, "best fit chooses exact smaller hole");
    handles[3] = bind_object(&table, request(1, 7, UINT64_C(0x4000)),
                             &dvas[3]);
    check(dvas[3] == large_hole_dva,
          "best fit then uses the smaller remaining interior hole");
    (void)handles;
}

static void test_address_space_exhaustion(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_bind_request half =
        request(1, 1, UINT64_C(0x2000000));
    struct ntasi_agx_timestamp_bind_request page =
        request(1, 3, UINT64_C(0x4000));
    struct ntasi_agx_timestamp_bind_transaction transaction;

    ntasi_agx_timestamp_table_init(&table);
    (void)bind_object(&table, half, NULL);
    half.bo_handle = 2;
    (void)bind_object(&table, half, NULL);
    check(ntasi_agx_timestamp_bind_prepare(&table, &page, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_ADDRESS_SPACE,
          "full timestamp window reports address-space exhaustion");
}

static void test_fixed_capacity(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_bind_transaction transaction;
    struct ntasi_agx_timestamp_bind_request req =
        request(1, 1, UINT64_C(0x4000));
    uint32_t index;

    ntasi_agx_timestamp_table_init(&table);
    for (index = 0; index < NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY; ++index) {
        req.bo_handle = index + 1u;
        (void)bind_object(&table, req, NULL);
    }
    req.bo_handle = 1000;
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_CAPACITY,
          "fixed table capacity is fail-closed");
}

static void test_ownership_resolve_and_stale(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_unbind_transaction transaction = {0};
    struct ntasi_agx_timestamp_bind_request req =
        request(UINT64_C(0xaaaa), 19, UINT64_C(0x8000));
    uint64_t dva;
    uint64_t resolved = UINT64_MAX;
    uint32_t handle;

    req.bo_size = UINT64_C(0x10000);
    req.offset = UINT64_C(0x8000);
    ntasi_agx_timestamp_table_init(&table);
    handle = bind_object(&table, req, &dva);
    check(ntasi_agx_timestamp_resolve(&table, req.owner_id, handle,
                                       UINT64_C(0x7ff8), &resolved) ==
              NTASI_AGX_TIMESTAMP_OK &&
              resolved == dva + UINT64_C(0x7ff8),
          "last eight bytes resolve exactly");
    resolved = UINT64_MAX;
    check(ntasi_agx_timestamp_resolve(&table, req.owner_id, handle,
                                       UINT64_C(0x7ff9), &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_RANGE &&
              resolved == UINT64_MAX,
          "fewer than eight remaining bytes rejected");
    check(ntasi_agx_timestamp_resolve(&table, req.owner_id, handle,
                                       UINT64_MAX, &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_OVERFLOW,
          "timestamp offset plus eight overflow rejected");
    check(ntasi_agx_timestamp_resolve(&table, UINT64_C(0xbbbb), handle,
                                       0, &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP,
          "wrong-file resolve rejected");
    check(ntasi_agx_timestamp_unbind_prepare(&table, UINT64_C(0xbbbb), handle,
                                              &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP,
          "wrong-file unbind rejected");
    unbind_object(&table, req.owner_id, handle, 1);
    check(ntasi_agx_timestamp_unbind_prepare(&table, req.owner_id, handle,
                                              &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_STALE,
          "double unbind is stale after immediate reclaim");
    check(ntasi_agx_timestamp_resolve(&table, req.owner_id, handle, 0,
                                       &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_STALE,
          "old handle remains stale");
}

static void test_retention_hides_then_reclaims(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_reference ref1 = {0};
    struct ntasi_agx_timestamp_reference ref2 = {0};
    struct ntasi_agx_timestamp_reference scratch = {0};
    uint64_t original_dva;
    uint64_t next_dva;
    uint64_t resolved = UINT64_MAX;
    uint32_t handle;
    uint32_t next_handle;

    ntasi_agx_timestamp_table_init(&table);
    handle = bind_object(&table, request(1, 1, UINT64_C(0x4000)),
                         &original_dva);
    check(ntasi_agx_timestamp_retain(&table, 1, handle, &ref1) ==
              NTASI_AGX_TIMESTAMP_OK &&
              ref1.active == 1 && ref1.bo_handle == 1 &&
              ref1.dva == original_dva,
          "first in-flight reference retains full mapping identity");
    check(ntasi_agx_timestamp_retain(&table, 1, handle, &ref2) ==
              NTASI_AGX_TIMESTAMP_OK,
          "multiple submissions may retain object");
    unbind_object(&table, 1, handle, 0);
    check(ntasi_agx_timestamp_resolve(&table, 1, handle, 0, &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE,
          "hidden object no longer resolves");
    check(ntasi_agx_timestamp_retain(&table, 1, handle, &scratch) ==
              NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE,
          "hidden object cannot gain new references");
    {
        struct ntasi_agx_timestamp_unbind_transaction transaction = {0};
        check(ntasi_agx_timestamp_unbind_prepare(&table, 1, handle,
                                                  &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE,
              "double unbind rejected while retained");
    }

    next_handle = bind_object(&table, request(1, 2, UINT64_C(0x4000)),
                              &next_dva);
    check(next_dva == original_dva + UINT64_C(0x4000),
          "hidden retained DVA cannot be reused");
    check(ntasi_agx_timestamp_release(&table, &ref1) ==
              NTASI_AGX_TIMESTAMP_OK,
          "release first retained reference");
    check(ntasi_agx_timestamp_release(&table, &ref1) ==
              NTASI_AGX_TIMESTAMP_ERR_ARGUMENT,
          "same reference cannot be released twice");
    check(ntasi_agx_timestamp_release(&table, &ref2) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE && ref2.active == 1,
          "ordinary release preserves final hidden mapping identity");
    final_release(&table, &ref2);
    check(ntasi_agx_timestamp_resolve(&table, 1, handle, 0, &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_STALE,
          "reclaimed retained object handle becomes stale");

    unbind_object(&table, 1, next_handle, 1);
    (void)bind_object(&table, request(1, 3, UINT64_C(0x4000)), &next_dva);
    check(next_dva == original_dva,
          "DVA reclaimed only after final reference release");
}

static void test_reference_tamper_and_generation_exhaustion(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_reference reference = {0};
    struct ntasi_agx_timestamp_bind_request req =
        request(1, 1, UINT64_C(0x4000));
    struct ntasi_agx_timestamp_bind_transaction transaction;
    uint32_t handle;

    ntasi_agx_timestamp_table_init(&table);
    handle = bind_object(&table, req, NULL);
    check(ntasi_agx_timestamp_retain(&table, 1, handle, &reference) ==
              NTASI_AGX_TIMESTAMP_OK,
          "retain for tamper test");
    reference.bo_handle++;
    check(ntasi_agx_timestamp_release(&table, &reference) ==
              NTASI_AGX_TIMESTAMP_ERR_STALE,
          "tampered reference rejected");
    reference.bo_handle--;
    check(ntasi_agx_timestamp_release(&table, &reference) ==
              NTASI_AGX_TIMESTAMP_OK,
          "untampered reference releases");
    unbind_object(&table, 1, handle, 1);
    table.slots[0].generation = NTASI_AGX_TIMESTAMP_GENERATION_MAX;
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK && transaction.slot_index == 1,
          "generation-exhausted free slot is permanently skipped");
    check(ntasi_agx_timestamp_bind_abort(&table, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "abort generation test transaction");
}

static void test_unbind_transaction_abort_preserves_identity(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_unbind_transaction transaction = {0};
    struct ntasi_agx_timestamp_unbind_transaction copy;
    struct ntasi_agx_timestamp_bo_references bo_refs = {0};
    uint64_t original_dva;
    uint64_t second_dva;
    uint64_t resolved = UINT64_MAX;
    uint32_t handle;
    uint32_t second;

    ntasi_agx_timestamp_table_init(&table);
    handle = bind_object(&table, request(1, 11, UINT64_C(0x4000)),
                         &original_dva);
    check(ntasi_agx_timestamp_unbind_prepare(&table, 1, handle,
                                              &transaction) ==
              NTASI_AGX_TIMESTAMP_OK &&
              transaction.requires_uat_unmap == 1 &&
              transaction.dva == original_dva &&
              transaction.bo_handle == 11 &&
              transaction.range == UINT64_C(0x4000),
          "zero-reference unbind returns exact platform-unmap identity");
    copy = transaction;
    check(ntasi_agx_timestamp_resolve(&table, 1, handle, 0, &resolved) ==
              NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE,
          "unbind prepare hides handle before platform unmap");
    check(ntasi_agx_timestamp_query_bo_references(&table, 1, 11, &bo_refs) ==
              NTASI_AGX_TIMESTAMP_OK && bo_refs.object_count == 1 &&
              bo_refs.mapped_bytes == UINT64_C(0x4000),
          "BO remains referenced while unbind is prepared");
    second = bind_object(&table, request(1, 12, UINT64_C(0x4000)),
                         &second_dva);
    check(second_dva == original_dva + UINT64_C(0x4000),
          "prepared unbind keeps DVA reserved");
    transaction.bo_handle++;
    check(ntasi_agx_timestamp_unbind_commit(&table, &transaction) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "tampered unbind transaction cannot erase identity");
    transaction.bo_handle--;
    check(ntasi_agx_timestamp_unbind_abort(&table, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "failed platform unmap abort restores object");
    check(ntasi_agx_timestamp_resolve(&table, 1, handle, 0, &resolved) ==
              NTASI_AGX_TIMESTAMP_OK && resolved == original_dva,
          "unbind abort restores same visible mapping");
    check(ntasi_agx_timestamp_unbind_abort(&table, &copy) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "copied unbind transaction is stale after abort");

    check(ntasi_agx_timestamp_unbind_prepare(&table, 1, handle,
                                              &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "unbind can retry after platform failure");
    copy = transaction;
    check(ntasi_agx_timestamp_unbind_commit(&table, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "successful UAT unmap commit reclaims object");
    check(ntasi_agx_timestamp_unbind_commit(&table, &copy) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "copied unbind transaction cannot reclaim twice");
    check(ntasi_agx_timestamp_query_bo_references(&table, 1, 11, &bo_refs) ==
              NTASI_AGX_TIMESTAMP_OK && bo_refs.object_count == 0 &&
              bo_refs.mapped_bytes == 0,
          "BO reference clears only after unbind commit");
    unbind_object(&table, 1, second, 1);
}

static void test_final_release_transaction_abort_preserves_identity(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_reference first = {0};
    struct ntasi_agx_timestamp_reference final = {0};
    struct ntasi_agx_timestamp_release_transaction transaction = {0};
    struct ntasi_agx_timestamp_release_transaction copy;
    struct ntasi_agx_timestamp_bo_references bo_refs = {0};
    uint64_t dva;
    uint32_t handle;

    ntasi_agx_timestamp_table_init(&table);
    handle = bind_object(&table, request(9, 21, UINT64_C(0x8000)), &dva);
    check(ntasi_agx_timestamp_retain(&table, 9, handle, &first) ==
              NTASI_AGX_TIMESTAMP_OK &&
              ntasi_agx_timestamp_retain(&table, 9, handle, &final) ==
              NTASI_AGX_TIMESTAMP_OK,
          "two references retained for final-release transaction");
    unbind_object(&table, 9, handle, 0);
    check(ntasi_agx_timestamp_release(&table, &first) ==
              NTASI_AGX_TIMESTAMP_OK,
          "nonfinal hidden reference releases without UAT unmap");
    check(ntasi_agx_timestamp_final_release_prepare(&table, &final,
                                                     &transaction) ==
              NTASI_AGX_TIMESTAMP_OK && transaction.dva == dva &&
              transaction.bo_handle == 21 &&
              transaction.range == UINT64_C(0x8000) && final.active == 1,
          "final release prepare retains exact identity and reference");
    copy = transaction;
    check(ntasi_agx_timestamp_release(&table, &final) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE && final.active == 1,
          "ordinary release cannot race prepared final unmap");
    check(ntasi_agx_timestamp_query_bo_references(&table, 9, 21, &bo_refs) ==
              NTASI_AGX_TIMESTAMP_OK && bo_refs.object_count == 1 &&
              bo_refs.retained_reference_count == 1 &&
              bo_refs.mapped_bytes == UINT64_C(0x8000),
          "prepared final release still pins BO and mapping");
    transaction.range += NTASI_AGX_TIMESTAMP_ALIGNMENT;
    check(ntasi_agx_timestamp_final_release_commit(&table, &transaction,
                                                    &final) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "tampered final-release transaction cannot reclaim mapping");
    transaction.range -= NTASI_AGX_TIMESTAMP_ALIGNMENT;
    check(ntasi_agx_timestamp_final_release_abort(&table, &transaction) ==
              NTASI_AGX_TIMESTAMP_OK && final.active == 1,
          "failed final UAT unmap abort preserves caller reference");
    check(ntasi_agx_timestamp_final_release_abort(&table, &copy) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "copied final-release transaction is stale after abort");
    check(ntasi_agx_timestamp_release(&table, &final) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "aborted final release remains explicitly transactional");

    check(ntasi_agx_timestamp_final_release_prepare(&table, &final,
                                                     &transaction) ==
              NTASI_AGX_TIMESTAMP_OK,
          "final release can retry after UAT-unmap failure");
    copy = transaction;
    check(ntasi_agx_timestamp_final_release_commit(&table, &transaction,
                                                    &final) ==
              NTASI_AGX_TIMESTAMP_OK && final.active == 0,
          "successful final UAT unmap consumes reference and slot");
    check(ntasi_agx_timestamp_final_release_commit(&table, &copy, &final) ==
              NTASI_AGX_TIMESTAMP_ERR_STATE,
          "copied final-release transaction cannot reclaim twice");
    check(ntasi_agx_timestamp_query_bo_references(&table, 9, 21, &bo_refs) ==
              NTASI_AGX_TIMESTAMP_OK && bo_refs.object_count == 0 &&
              bo_refs.retained_reference_count == 0,
          "final release commit removes last BO reference");
}

static void test_owner_enumeration_and_bo_queries(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_bind_request req;
    struct ntasi_agx_timestamp_bind_transaction prepared = {0};
    struct ntasi_agx_timestamp_unbind_transaction unbind = {0};
    struct ntasi_agx_timestamp_object_info object = {0};
    struct ntasi_agx_timestamp_bo_references bo_refs = {0};
    uint32_t cursor = 0;
    uint32_t first;
    uint32_t other_owner;

    ntasi_agx_timestamp_table_init(&table);
    first = bind_object(&table, request(1, 31, UINT64_C(0x4000)), NULL);
    req = request(1, 31, UINT64_C(0x8000));
    check(ntasi_agx_timestamp_bind_prepare(&table, &req, &prepared) ==
              NTASI_AGX_TIMESTAMP_OK,
          "owner enumeration includes bind-prepared objects");
    other_owner = bind_object(&table, request(2, 31, UINT64_C(0x4000)), NULL);
    check(ntasi_agx_timestamp_unbind_prepare(&table, 1, first, &unbind) ==
              NTASI_AGX_TIMESTAMP_OK,
          "owner enumeration includes teardown transaction");

    check(ntasi_agx_timestamp_owner_enumerate(&table, 1, &cursor, &object) ==
              NTASI_AGX_TIMESTAMP_OK && object.owner_id == 1 &&
              object.bo_handle == 31 &&
              object.state == NTASI_AGX_TIMESTAMP_SLOT_UNBIND_PREPARED,
          "enumeration returns first owner's unbind-prepared object");
    check(ntasi_agx_timestamp_owner_enumerate(&table, 1, &cursor, &object) ==
              NTASI_AGX_TIMESTAMP_OK && object.owner_id == 1 &&
              object.object_handle == prepared.object_handle &&
              object.state == NTASI_AGX_TIMESTAMP_SLOT_PREPARED,
          "enumeration returns same owner's bind-prepared object");
    check(ntasi_agx_timestamp_owner_enumerate(&table, 1, &cursor, &object) ==
              NTASI_AGX_TIMESTAMP_ERR_NOT_FOUND &&
              cursor == NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY,
          "enumeration terminates without leaking other owner");
    check(ntasi_agx_timestamp_query_bo_references(&table, 1, 31, &bo_refs) ==
              NTASI_AGX_TIMESTAMP_OK && bo_refs.object_count == 2 &&
              bo_refs.retained_reference_count == 0 &&
              bo_refs.mapped_bytes == UINT64_C(0xc000),
          "BO query aggregates all nonfree states for one owner only");
    check(ntasi_agx_timestamp_query_bo_references(&table, 1, 99, &bo_refs) ==
              NTASI_AGX_TIMESTAMP_OK && bo_refs.object_count == 0 &&
              bo_refs.mapped_bytes == 0,
          "unreferenced BO query returns a zero aggregate");

    check(ntasi_agx_timestamp_unbind_abort(&table, &unbind) ==
              NTASI_AGX_TIMESTAMP_OK,
          "enumerated teardown can still abort");
    unbind_object(&table, 1, first, 1);
    check(ntasi_agx_timestamp_bind_abort(&table, &prepared) ==
              NTASI_AGX_TIMESTAMP_OK,
          "enumerated bind transaction can still abort");
    unbind_object(&table, 2, other_owner, 1);
}

static void test_teardown_transaction_overflow(void)
{
    struct ntasi_agx_timestamp_table table;
    struct ntasi_agx_timestamp_reference reference = {0};
    struct ntasi_agx_timestamp_unbind_transaction unbind = {0};
    struct ntasi_agx_timestamp_release_transaction release = {0};
    uint32_t handle;

    ntasi_agx_timestamp_table_init(&table);
    handle = bind_object(&table, request(1, 41, UINT64_C(0x4000)), NULL);
    table.next_transaction_id = 0;
    check(ntasi_agx_timestamp_unbind_prepare(&table, 1, handle, &unbind) ==
              NTASI_AGX_TIMESTAMP_ERR_OVERFLOW,
          "unbind transaction-id exhaustion leaves visible object intact");
    table.next_transaction_id = 10;
    check(ntasi_agx_timestamp_retain(&table, 1, handle, &reference) ==
              NTASI_AGX_TIMESTAMP_OK,
          "object remains usable after unbind transaction overflow");
    unbind_object(&table, 1, handle, 0);
    table.next_transaction_id = 0;
    check(ntasi_agx_timestamp_final_release_prepare(&table, &reference,
                                                     &release) ==
              NTASI_AGX_TIMESTAMP_ERR_OVERFLOW && reference.active == 1,
          "final-release transaction-id exhaustion preserves reference");
    table.next_transaction_id = 11;
    final_release(&table, &reference);
}

int main(void)
{
    test_constants_and_null();
    test_transaction_visibility_and_abort();
    test_validation_and_overflow();
    test_best_fit_holes();
    test_address_space_exhaustion();
    test_fixed_capacity();
    test_ownership_resolve_and_stale();
    test_retention_hides_then_reclaims();
    test_reference_tamper_and_generation_exhaustion();
    test_unbind_transaction_abort_preserves_identity();
    test_final_release_transaction_abort_preserves_identity();
    test_owner_enumeration_and_bo_queries();
    test_teardown_transaction_overflow();
    printf("agx_timestamp_object: %u checks passed\n", checks);
    return 0;
}
