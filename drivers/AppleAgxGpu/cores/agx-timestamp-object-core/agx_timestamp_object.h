/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_TIMESTAMP_OBJECT_H
#define NTASI_AGX_TIMESTAMP_OBJECT_H

#include <stdint.h>

/* Linux Asahi 030248d gpu.rs IOVA_KERN_TIMESTAMP_RANGE. */
#define NTASI_AGX_TIMESTAMP_DVA_BASE UINT64_C(0xffffffae10000000)
#define NTASI_AGX_TIMESTAMP_DVA_END UINT64_C(0xffffffae14000000)
#define NTASI_AGX_TIMESTAMP_ALIGNMENT UINT64_C(0x4000)

/* This portable core is deliberately allocation-free. */
#define NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY 64u
#define NTASI_AGX_TIMESTAMP_SLOT_BITS 7u
#define NTASI_AGX_TIMESTAMP_SLOT_MASK UINT32_C(0x7f)
#define NTASI_AGX_TIMESTAMP_GENERATION_MAX UINT32_C(0x01ffffff)

enum ntasi_agx_timestamp_status {
    NTASI_AGX_TIMESTAMP_OK = 0,
    NTASI_AGX_TIMESTAMP_ERR_ARGUMENT = -1,
    NTASI_AGX_TIMESTAMP_ERR_ALIGNMENT = -2,
    NTASI_AGX_TIMESTAMP_ERR_RANGE = -3,
    NTASI_AGX_TIMESTAMP_ERR_OVERFLOW = -4,
    NTASI_AGX_TIMESTAMP_ERR_CAPACITY = -5,
    NTASI_AGX_TIMESTAMP_ERR_ADDRESS_SPACE = -6,
    NTASI_AGX_TIMESTAMP_ERR_STATE = -7,
    NTASI_AGX_TIMESTAMP_ERR_STALE = -8,
    NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP = -9,
    NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE = -10,
    NTASI_AGX_TIMESTAMP_ERR_REFCOUNT = -11,
    NTASI_AGX_TIMESTAMP_ERR_NOT_FOUND = -12,
};

enum ntasi_agx_timestamp_slot_state {
    NTASI_AGX_TIMESTAMP_SLOT_FREE = 0,
    NTASI_AGX_TIMESTAMP_SLOT_PREPARED = 1,
    NTASI_AGX_TIMESTAMP_SLOT_VISIBLE = 2,
    NTASI_AGX_TIMESTAMP_SLOT_HIDDEN = 3,
    NTASI_AGX_TIMESTAMP_SLOT_UNBIND_PREPARED = 4,
    NTASI_AGX_TIMESTAMP_SLOT_RELEASE_PREPARED = 5,
};

struct ntasi_agx_timestamp_bind_request {
    uint64_t owner_id;
    uint32_t bo_handle;
    uint32_t reserved;
    uint64_t bo_size;
    uint64_t offset;
    uint64_t range;
};

struct ntasi_agx_timestamp_bind_transaction {
    uint64_t transaction_id;
    uint64_t owner_id;
    uint64_t dva;
    uint64_t range;
    uint32_t object_handle;
    uint32_t slot_index;
};

struct ntasi_agx_timestamp_reference {
    uint64_t owner_id;
    uint64_t dva;
    uint64_t bo_offset;
    uint64_t range;
    uint32_t object_handle;
    uint32_t bo_handle;
    uint32_t slot_index;
    uint32_t active;
};

struct ntasi_agx_timestamp_unbind_transaction {
    uint64_t transaction_id;
    uint64_t owner_id;
    uint64_t dva;
    uint64_t bo_offset;
    uint64_t range;
    uint32_t object_handle;
    uint32_t bo_handle;
    uint32_t slot_index;
    uint32_t requires_uat_unmap;
};

struct ntasi_agx_timestamp_release_transaction {
    uint64_t transaction_id;
    uint64_t owner_id;
    uint64_t dva;
    uint64_t bo_offset;
    uint64_t range;
    uint32_t object_handle;
    uint32_t bo_handle;
    uint32_t slot_index;
    uint32_t reserved;
};

struct ntasi_agx_timestamp_object_info {
    uint64_t owner_id;
    uint64_t dva;
    uint64_t bo_offset;
    uint64_t range;
    uint32_t object_handle;
    uint32_t bo_handle;
    uint32_t slot_index;
    uint32_t references;
    uint32_t state;
    uint32_t reserved;
};

struct ntasi_agx_timestamp_bo_references {
    uint64_t mapped_bytes;
    uint64_t retained_reference_count;
    uint32_t object_count;
    uint32_t reserved;
};

struct ntasi_agx_timestamp_slot {
    uint64_t transaction_id;
    uint64_t owner_id;
    uint64_t dva;
    uint64_t bo_offset;
    uint64_t range;
    uint32_t object_handle;
    uint32_t bo_handle;
    uint32_t generation;
    uint32_t references;
    uint32_t state;
};

struct ntasi_agx_timestamp_table {
    struct ntasi_agx_timestamp_slot
        slots[NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY];
    uint64_t next_transaction_id;
};

/* The caller serializes all operations on a table. */
void ntasi_agx_timestamp_table_init(struct ntasi_agx_timestamp_table *table);

/* Prepare reserves both a fixed-capacity slot and a best-fit, unguarded DVA
 * interval. It does not publish the object handle. */
int ntasi_agx_timestamp_bind_prepare(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_bind_request *request,
    struct ntasi_agx_timestamp_bind_transaction *transaction);

/* Commit publishes the prepared object handle. Abort releases an unpublished
 * reservation. Both reject stale or copied transactions after first use. */
int ntasi_agx_timestamp_bind_commit(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_bind_transaction *transaction,
    uint32_t *object_handle);
int ntasi_agx_timestamp_bind_abort(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_bind_transaction *transaction);

/* Handle zero is the ABI null timestamp and always resolves to DVA zero.
 * Every nonzero timestamp needs eight bytes at offset within the bound range. */
int ntasi_agx_timestamp_resolve(
    const struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t object_handle,
    uint64_t offset,
    uint64_t *dva);

/* Retain is allowed only while an object is visible. Ordinary release cannot
 * consume the final reference of a hidden object: that release owns the UAT
 * unmap and must use the prepare/commit/abort transaction below. */
int ntasi_agx_timestamp_retain(
    struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t object_handle,
    struct ntasi_agx_timestamp_reference *reference);
int ntasi_agx_timestamp_release(
    struct ntasi_agx_timestamp_table *table,
    struct ntasi_agx_timestamp_reference *reference);

/* Unbind prepare hides the handle and returns the exact UAT/BO identity. When
 * requires_uat_unmap is one, commit is legal only after the platform unmap
 * succeeds. With retained references it is zero: commit leaves a hidden object
 * whose final release later owns the unmap. Abort makes the handle visible
 * again. Neither failure path erases identity or changes the generation. */
int ntasi_agx_timestamp_unbind_prepare(
    struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t object_handle,
    struct ntasi_agx_timestamp_unbind_transaction *transaction);
int ntasi_agx_timestamp_unbind_commit(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_unbind_transaction *transaction);
int ntasi_agx_timestamp_unbind_abort(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_unbind_transaction *transaction);

/* Prepare is accepted only for the sole remaining reference of a hidden
 * object. It leaves both the slot reference count and caller reference active
 * until commit. Commit, after successful UAT unmap, consumes the reference and
 * reclaims the slot. Abort restores HIDDEN and leaves the reference reusable. */
int ntasi_agx_timestamp_final_release_prepare(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_reference *reference,
    struct ntasi_agx_timestamp_release_transaction *transaction);
int ntasi_agx_timestamp_final_release_commit(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_release_transaction *transaction,
    struct ntasi_agx_timestamp_reference *reference);
int ntasi_agx_timestamp_final_release_abort(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_release_transaction *transaction);

/* Enumeration includes every non-free state, including bind and teardown
 * transactions. Set *cursor to zero before the first call; it advances past
 * each returned slot. NOT_FOUND leaves the cursor at capacity. */
int ntasi_agx_timestamp_owner_enumerate(
    const struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t *cursor,
    struct ntasi_agx_timestamp_object_info *object);

/* BO references include every non-free object state. This is the BO-destroy
 * gate: object_count == 0 is the only unreferenced result. */
int ntasi_agx_timestamp_query_bo_references(
    const struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t bo_handle,
    struct ntasi_agx_timestamp_bo_references *references);

#endif /* NTASI_AGX_TIMESTAMP_OBJECT_H */
