/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_timestamp_object.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>

_Static_assert(NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY <
                   NTASI_AGX_TIMESTAMP_SLOT_MASK,
               "slot index fits encoded object handle");
_Static_assert((NTASI_AGX_TIMESTAMP_DVA_BASE &
                (NTASI_AGX_TIMESTAMP_ALIGNMENT - 1u)) == 0,
               "timestamp DVA base is aligned");
_Static_assert((NTASI_AGX_TIMESTAMP_DVA_END &
                (NTASI_AGX_TIMESTAMP_ALIGNMENT - 1u)) == 0,
               "timestamp DVA end is aligned");

static int add_u64(uint64_t left, uint64_t right, uint64_t *sum)
{
    if (left > UINT64_MAX - right)
        return NTASI_AGX_TIMESTAMP_ERR_OVERFLOW;
    *sum = left + right;
    return NTASI_AGX_TIMESTAMP_OK;
}

static int transaction_matches(
    const struct ntasi_agx_timestamp_slot *slot,
    const struct ntasi_agx_timestamp_bind_transaction *transaction,
    uint32_t slot_index)
{
    return slot->state == NTASI_AGX_TIMESTAMP_SLOT_PREPARED &&
           transaction->slot_index == slot_index &&
           slot->transaction_id == transaction->transaction_id &&
           slot->owner_id == transaction->owner_id &&
           slot->object_handle == transaction->object_handle &&
           slot->dva == transaction->dva && slot->range == transaction->range;
}

static int reference_matches(
    const struct ntasi_agx_timestamp_slot *slot,
    const struct ntasi_agx_timestamp_reference *reference,
    uint32_t slot_index)
{
    return reference->active == 1 && reference->owner_id != 0 &&
           reference->object_handle != 0 &&
           reference->slot_index == slot_index &&
           slot->object_handle == reference->object_handle &&
           slot->owner_id == reference->owner_id &&
           slot->dva == reference->dva &&
           slot->bo_offset == reference->bo_offset &&
           slot->range == reference->range &&
           slot->bo_handle == reference->bo_handle;
}

static int unbind_transaction_matches(
    const struct ntasi_agx_timestamp_slot *slot,
    const struct ntasi_agx_timestamp_unbind_transaction *transaction,
    uint32_t slot_index)
{
    return slot->state == NTASI_AGX_TIMESTAMP_SLOT_UNBIND_PREPARED &&
           transaction->slot_index == slot_index &&
           slot->transaction_id == transaction->transaction_id &&
           slot->owner_id == transaction->owner_id &&
           slot->object_handle == transaction->object_handle &&
           slot->bo_handle == transaction->bo_handle &&
           slot->dva == transaction->dva &&
           slot->bo_offset == transaction->bo_offset &&
           slot->range == transaction->range &&
           transaction->requires_uat_unmap ==
               (slot->references == 0 ? 1u : 0u);
}

static int release_transaction_matches(
    const struct ntasi_agx_timestamp_slot *slot,
    const struct ntasi_agx_timestamp_release_transaction *transaction,
    uint32_t slot_index)
{
    return slot->state == NTASI_AGX_TIMESTAMP_SLOT_RELEASE_PREPARED &&
           slot->references == 1 && transaction->reserved == 0 &&
           transaction->slot_index == slot_index &&
           slot->transaction_id == transaction->transaction_id &&
           slot->owner_id == transaction->owner_id &&
           slot->object_handle == transaction->object_handle &&
           slot->bo_handle == transaction->bo_handle &&
           slot->dva == transaction->dva &&
           slot->bo_offset == transaction->bo_offset &&
           slot->range == transaction->range;
}

static void reclaim_slot(struct ntasi_agx_timestamp_slot *slot)
{
    uint32_t generation = slot->generation;

    memset(slot, 0, sizeof(*slot));
    slot->generation = generation;
}

static int decode_handle(uint32_t object_handle, uint32_t *slot_index)
{
    uint32_t encoded_slot;

    if (object_handle == 0 || slot_index == NULL)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    encoded_slot = object_handle & NTASI_AGX_TIMESTAMP_SLOT_MASK;
    if (encoded_slot == 0 || encoded_slot > NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_STALE;
    *slot_index = encoded_slot - 1u;
    return NTASI_AGX_TIMESTAMP_OK;
}

static int lookup_slot(const struct ntasi_agx_timestamp_table *table,
                       uint64_t owner_id,
                       uint32_t object_handle,
                       uint32_t *slot_index)
{
    const struct ntasi_agx_timestamp_slot *slot;
    uint32_t index;
    int status;

    if (table == NULL || owner_id == 0)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    status = decode_handle(object_handle, &index);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    slot = &table->slots[index];
    if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_FREE ||
        slot->object_handle != object_handle)
        return NTASI_AGX_TIMESTAMP_ERR_STALE;
    if (slot->owner_id != owner_id)
        return NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP;
    if (slot_index != NULL)
        *slot_index = index;
    return NTASI_AGX_TIMESTAMP_OK;
}

static int find_free_slot(const struct ntasi_agx_timestamp_table *table,
                          uint32_t *slot_index)
{
    uint32_t index;

    for (index = 0; index < NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY; ++index) {
        if (table->slots[index].state == NTASI_AGX_TIMESTAMP_SLOT_FREE &&
            table->slots[index].generation <
                NTASI_AGX_TIMESTAMP_GENERATION_MAX) {
            *slot_index = index;
            return NTASI_AGX_TIMESTAMP_OK;
        }
    }
    return NTASI_AGX_TIMESTAMP_ERR_CAPACITY;
}

static void sort_occupied_by_dva(const struct ntasi_agx_timestamp_table *table,
                                 uint32_t *indices,
                                 uint32_t count)
{
    uint32_t i;

    for (i = 1; i < count; ++i) {
        uint32_t current = indices[i];
        uint32_t position = i;

        while (position > 0 &&
               table->slots[indices[position - 1u]].dva >
                   table->slots[current].dva) {
            indices[position] = indices[position - 1u];
            --position;
        }
        indices[position] = current;
    }
}

static int find_best_fit_dva(const struct ntasi_agx_timestamp_table *table,
                             uint64_t range,
                             uint64_t *dva)
{
    uint32_t occupied[NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY];
    uint32_t count = 0;
    uint32_t index;
    uint64_t cursor = NTASI_AGX_TIMESTAMP_DVA_BASE;
    uint64_t best_start = 0;
    uint64_t best_size = UINT64_MAX;

    for (index = 0; index < NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY; ++index) {
        if (table->slots[index].state != NTASI_AGX_TIMESTAMP_SLOT_FREE)
            occupied[count++] = index;
    }
    sort_occupied_by_dva(table, occupied, count);

    for (index = 0; index <= count; ++index) {
        uint64_t hole_end = index == count
                                ? NTASI_AGX_TIMESTAMP_DVA_END
                                : table->slots[occupied[index]].dva;
        uint64_t hole_size;

        if (hole_end < cursor)
            return NTASI_AGX_TIMESTAMP_ERR_STATE;
        hole_size = hole_end - cursor;
        if (hole_size >= range &&
            (hole_size < best_size ||
             (hole_size == best_size && cursor < best_start))) {
            best_start = cursor;
            best_size = hole_size;
        }
        if (index != count) {
            const struct ntasi_agx_timestamp_slot *slot =
                &table->slots[occupied[index]];
            uint64_t next;

            if (add_u64(slot->dva, slot->range, &next) !=
                    NTASI_AGX_TIMESTAMP_OK ||
                next > NTASI_AGX_TIMESTAMP_DVA_END)
                return NTASI_AGX_TIMESTAMP_ERR_STATE;
            cursor = next;
        }
    }

    if (best_size == UINT64_MAX)
        return NTASI_AGX_TIMESTAMP_ERR_ADDRESS_SPACE;
    *dva = best_start;
    return NTASI_AGX_TIMESTAMP_OK;
}

void ntasi_agx_timestamp_table_init(struct ntasi_agx_timestamp_table *table)
{
    if (table == NULL)
        return;
    memset(table, 0, sizeof(*table));
    table->next_transaction_id = 1;
}

int ntasi_agx_timestamp_bind_prepare(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_bind_request *request,
    struct ntasi_agx_timestamp_bind_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;
    struct ntasi_agx_timestamp_bind_transaction next = {0};
    uint64_t end_offset;
    uint64_t dva;
    uint32_t slot_index;
    uint32_t generation;
    uint32_t object_handle;
    int status;

    if (table == NULL || request == NULL || transaction == NULL ||
        request->owner_id == 0 || request->bo_handle == 0 ||
        request->reserved != 0 || request->range == 0)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    if (((request->offset | request->range) &
         (NTASI_AGX_TIMESTAMP_ALIGNMENT - 1u)) != 0)
        return NTASI_AGX_TIMESTAMP_ERR_ALIGNMENT;
    status = add_u64(request->offset, request->range, &end_offset);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    if (end_offset > request->bo_size)
        return NTASI_AGX_TIMESTAMP_ERR_RANGE;
    if (request->range >
        NTASI_AGX_TIMESTAMP_DVA_END - NTASI_AGX_TIMESTAMP_DVA_BASE)
        return NTASI_AGX_TIMESTAMP_ERR_ADDRESS_SPACE;
    if (table->next_transaction_id == 0)
        return NTASI_AGX_TIMESTAMP_ERR_OVERFLOW;

    status = find_free_slot(table, &slot_index);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    status = find_best_fit_dva(table, request->range, &dva);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;

    slot = &table->slots[slot_index];
    generation = slot->generation + 1u;
    object_handle = (generation << NTASI_AGX_TIMESTAMP_SLOT_BITS) |
                    (slot_index + 1u);
    if (object_handle == 0)
        return NTASI_AGX_TIMESTAMP_ERR_OVERFLOW;

    slot->transaction_id = table->next_transaction_id++;
    slot->owner_id = request->owner_id;
    slot->dva = dva;
    slot->bo_offset = request->offset;
    slot->range = request->range;
    slot->object_handle = object_handle;
    slot->bo_handle = request->bo_handle;
    slot->generation = generation;
    slot->references = 0;
    slot->state = NTASI_AGX_TIMESTAMP_SLOT_PREPARED;

    next.transaction_id = slot->transaction_id;
    next.owner_id = slot->owner_id;
    next.dva = slot->dva;
    next.range = slot->range;
    next.object_handle = slot->object_handle;
    next.slot_index = slot_index;
    *transaction = next;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_bind_commit(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_bind_transaction *transaction,
    uint32_t *object_handle)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || transaction == NULL || object_handle == NULL ||
        transaction->transaction_id == 0 ||
        transaction->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[transaction->slot_index];
    if (!transaction_matches(slot, transaction, transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STATE;

    slot->state = NTASI_AGX_TIMESTAMP_SLOT_VISIBLE;
    slot->transaction_id = 0;
    *object_handle = slot->object_handle;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_bind_abort(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_bind_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || transaction == NULL ||
        transaction->transaction_id == 0 ||
        transaction->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[transaction->slot_index];
    if (!transaction_matches(slot, transaction, transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STATE;
    reclaim_slot(slot);
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_resolve(
    const struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t object_handle,
    uint64_t offset,
    uint64_t *dva)
{
    const struct ntasi_agx_timestamp_slot *slot;
    uint64_t end_offset;
    uint64_t resolved;
    uint32_t slot_index;
    int status;

    if (dva == NULL)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    if (object_handle == 0) {
        *dva = 0;
        return NTASI_AGX_TIMESTAMP_OK;
    }
    status = lookup_slot(table, owner_id, object_handle, &slot_index);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    slot = &table->slots[slot_index];
    if (slot->state != NTASI_AGX_TIMESTAMP_SLOT_VISIBLE)
        return NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE;
    status = add_u64(offset, UINT64_C(8), &end_offset);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    if (end_offset > slot->range)
        return NTASI_AGX_TIMESTAMP_ERR_RANGE;
    status = add_u64(slot->dva, offset, &resolved);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    *dva = resolved;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_retain(
    struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t object_handle,
    struct ntasi_agx_timestamp_reference *reference)
{
    struct ntasi_agx_timestamp_slot *slot;
    struct ntasi_agx_timestamp_reference next = {0};
    uint32_t slot_index;
    int status;

    if (reference == NULL)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    status = lookup_slot(table, owner_id, object_handle, &slot_index);
    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    slot = &table->slots[slot_index];
    if (slot->state != NTASI_AGX_TIMESTAMP_SLOT_VISIBLE)
        return NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE;
    if (slot->references == UINT32_MAX)
        return NTASI_AGX_TIMESTAMP_ERR_REFCOUNT;

    ++slot->references;
    next.owner_id = slot->owner_id;
    next.dva = slot->dva;
    next.bo_offset = slot->bo_offset;
    next.range = slot->range;
    next.object_handle = slot->object_handle;
    next.bo_handle = slot->bo_handle;
    next.slot_index = slot_index;
    next.active = 1;
    *reference = next;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_release(
    struct ntasi_agx_timestamp_table *table,
    struct ntasi_agx_timestamp_reference *reference)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || reference == NULL || reference->active != 1 ||
        reference->owner_id == 0 || reference->object_handle == 0 ||
        reference->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[reference->slot_index];
    if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_FREE ||
        slot->object_handle != reference->object_handle)
        return NTASI_AGX_TIMESTAMP_ERR_STALE;
    if (slot->owner_id != reference->owner_id)
        return NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP;
    if (slot->references == 0)
        return NTASI_AGX_TIMESTAMP_ERR_REFCOUNT;
    if (!reference_matches(slot, reference, reference->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STALE;
    if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_UNBIND_PREPARED ||
        slot->state == NTASI_AGX_TIMESTAMP_SLOT_RELEASE_PREPARED)
        return NTASI_AGX_TIMESTAMP_ERR_STATE;
    if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_HIDDEN &&
        slot->references == 1)
        return NTASI_AGX_TIMESTAMP_ERR_STATE;

    --slot->references;
    reference->active = 0;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_unbind_prepare(
    struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t object_handle,
    struct ntasi_agx_timestamp_unbind_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;
    struct ntasi_agx_timestamp_unbind_transaction next = {0};
    uint32_t slot_index;
    int status;

    if (transaction == NULL)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    status = lookup_slot(table, owner_id, object_handle, &slot_index);

    if (status != NTASI_AGX_TIMESTAMP_OK)
        return status;
    slot = &table->slots[slot_index];
    if (slot->state != NTASI_AGX_TIMESTAMP_SLOT_VISIBLE)
        return NTASI_AGX_TIMESTAMP_ERR_NOT_VISIBLE;
    if (table->next_transaction_id == 0)
        return NTASI_AGX_TIMESTAMP_ERR_OVERFLOW;

    slot->transaction_id = table->next_transaction_id++;
    slot->state = NTASI_AGX_TIMESTAMP_SLOT_UNBIND_PREPARED;
    next.transaction_id = slot->transaction_id;
    next.owner_id = slot->owner_id;
    next.dva = slot->dva;
    next.bo_offset = slot->bo_offset;
    next.range = slot->range;
    next.object_handle = slot->object_handle;
    next.bo_handle = slot->bo_handle;
    next.slot_index = slot_index;
    next.requires_uat_unmap = slot->references == 0 ? 1u : 0u;
    *transaction = next;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_unbind_commit(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_unbind_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || transaction == NULL ||
        transaction->transaction_id == 0 ||
        transaction->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY ||
        transaction->requires_uat_unmap > 1)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[transaction->slot_index];
    if (!unbind_transaction_matches(slot, transaction,
                                    transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STATE;

    if (transaction->requires_uat_unmap != 0) {
        reclaim_slot(slot);
    } else {
        slot->state = NTASI_AGX_TIMESTAMP_SLOT_HIDDEN;
        slot->transaction_id = 0;
    }
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_unbind_abort(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_unbind_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || transaction == NULL ||
        transaction->transaction_id == 0 ||
        transaction->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY ||
        transaction->requires_uat_unmap > 1)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[transaction->slot_index];
    if (!unbind_transaction_matches(slot, transaction,
                                    transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STATE;

    slot->state = NTASI_AGX_TIMESTAMP_SLOT_VISIBLE;
    slot->transaction_id = 0;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_final_release_prepare(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_reference *reference,
    struct ntasi_agx_timestamp_release_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;
    struct ntasi_agx_timestamp_release_transaction next = {0};

    if (table == NULL || reference == NULL || transaction == NULL ||
        reference->active != 1 || reference->owner_id == 0 ||
        reference->object_handle == 0 ||
        reference->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[reference->slot_index];
    if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_FREE ||
        slot->object_handle != reference->object_handle)
        return NTASI_AGX_TIMESTAMP_ERR_STALE;
    if (slot->owner_id != reference->owner_id)
        return NTASI_AGX_TIMESTAMP_ERR_OWNERSHIP;
    if (!reference_matches(slot, reference, reference->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STALE;
    if (slot->state != NTASI_AGX_TIMESTAMP_SLOT_HIDDEN ||
        slot->references != 1)
        return NTASI_AGX_TIMESTAMP_ERR_STATE;
    if (table->next_transaction_id == 0)
        return NTASI_AGX_TIMESTAMP_ERR_OVERFLOW;

    slot->transaction_id = table->next_transaction_id++;
    slot->state = NTASI_AGX_TIMESTAMP_SLOT_RELEASE_PREPARED;
    next.transaction_id = slot->transaction_id;
    next.owner_id = slot->owner_id;
    next.dva = slot->dva;
    next.bo_offset = slot->bo_offset;
    next.range = slot->range;
    next.object_handle = slot->object_handle;
    next.bo_handle = slot->bo_handle;
    next.slot_index = reference->slot_index;
    *transaction = next;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_final_release_commit(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_release_transaction *transaction,
    struct ntasi_agx_timestamp_reference *reference)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || transaction == NULL || reference == NULL ||
        transaction->transaction_id == 0 || transaction->reserved != 0 ||
        transaction->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[transaction->slot_index];
    if (!release_transaction_matches(slot, transaction,
                                     transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STATE;
    if (!reference_matches(slot, reference, transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STALE;

    reference->active = 0;
    reclaim_slot(slot);
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_final_release_abort(
    struct ntasi_agx_timestamp_table *table,
    const struct ntasi_agx_timestamp_release_transaction *transaction)
{
    struct ntasi_agx_timestamp_slot *slot;

    if (table == NULL || transaction == NULL ||
        transaction->transaction_id == 0 || transaction->reserved != 0 ||
        transaction->slot_index >= NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    slot = &table->slots[transaction->slot_index];
    if (!release_transaction_matches(slot, transaction,
                                     transaction->slot_index))
        return NTASI_AGX_TIMESTAMP_ERR_STATE;

    slot->state = NTASI_AGX_TIMESTAMP_SLOT_HIDDEN;
    slot->transaction_id = 0;
    return NTASI_AGX_TIMESTAMP_OK;
}

int ntasi_agx_timestamp_owner_enumerate(
    const struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t *cursor,
    struct ntasi_agx_timestamp_object_info *object)
{
    uint32_t index;

    if (table == NULL || owner_id == 0 || cursor == NULL || object == NULL ||
        *cursor > NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    for (index = *cursor; index < NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY;
         ++index) {
        const struct ntasi_agx_timestamp_slot *slot = &table->slots[index];
        struct ntasi_agx_timestamp_object_info next = {0};

        if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_FREE ||
            slot->owner_id != owner_id)
            continue;
        next.owner_id = slot->owner_id;
        next.dva = slot->dva;
        next.bo_offset = slot->bo_offset;
        next.range = slot->range;
        next.object_handle = slot->object_handle;
        next.bo_handle = slot->bo_handle;
        next.slot_index = index;
        next.references = slot->references;
        next.state = slot->state;
        *object = next;
        *cursor = index + 1u;
        return NTASI_AGX_TIMESTAMP_OK;
    }

    *cursor = NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY;
    return NTASI_AGX_TIMESTAMP_ERR_NOT_FOUND;
}

int ntasi_agx_timestamp_query_bo_references(
    const struct ntasi_agx_timestamp_table *table,
    uint64_t owner_id,
    uint32_t bo_handle,
    struct ntasi_agx_timestamp_bo_references *references)
{
    struct ntasi_agx_timestamp_bo_references next = {0};
    uint32_t index;

    if (table == NULL || owner_id == 0 || bo_handle == 0 ||
        references == NULL)
        return NTASI_AGX_TIMESTAMP_ERR_ARGUMENT;
    for (index = 0; index < NTASI_AGX_TIMESTAMP_OBJECT_CAPACITY; ++index) {
        const struct ntasi_agx_timestamp_slot *slot = &table->slots[index];

        if (slot->state == NTASI_AGX_TIMESTAMP_SLOT_FREE ||
            slot->owner_id != owner_id || slot->bo_handle != bo_handle)
            continue;
        ++next.object_count;
        next.retained_reference_count += slot->references;
        next.mapped_bytes += slot->range;
    }
    *references = next;
    return NTASI_AGX_TIMESTAMP_OK;
}
