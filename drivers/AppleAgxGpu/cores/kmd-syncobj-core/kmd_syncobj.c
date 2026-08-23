/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "kmd_syncobj.h"

#include <string.h>

/*
 * Implementation notes (design rationale not repeated in the header):
 *
 * EAGER PROPAGATION. transfer() records a (dst_handle, dst_point) <-
 * (src_handle, src_point) edge and then immediately runs propagate(), which
 * repeatedly resolves any edge whose source is already satisfied, until a
 * fixed point (no edge changes state). Because each resolved edge is
 * consumed (removed) and the edge table is bounded, propagate() always
 * terminates in at most NTASI_KMD_SYNCOBJ_MAX_EDGES outer passes -- no
 * cycle-detection heuristic is needed. Every other signal-shaped call
 * (signal(), timeline_signal()) also runs propagate() afterward, so a chain
 * like hk's queue_submit_empty() (wait-syncobj -> queue timeline ->
 * out-fence, hk_queue.c:45-77) settles as soon as the wait-syncobj's own
 * signal happens, with no further action needed from the caller. This keeps
 * query() and the wait evaluator simple, total, read-only functions of the
 * object table alone.
 *
 * WHY "SUBMIT" AND "TIMELINE_SIGNAL" ARE SEPARATE. A real submission
 * ioctl attaches an out-sync fence object to a timeline point synchronously
 * when it returns; the underlying GPU work (and thus the actual signal)
 * completes later, asynchronously. Collapsing "materialize" and "signal"
 * into one call would make DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT
 * unobservable in this model (there would be no window in which a point is
 * known-but-not-yet-signaled), so the two are modeled as distinct mutating
 * calls that a test can interleave with wait_begin()/wait_poll() to pin the
 * exact release ordering.
 *
 * LAZY KIND COMMITMENT (ensure_kind(), below). Every entry point that used
 * to simply reject a wrong-kind handle now instead calls ensure_kind(obj,
 * needed_kind): if obj is still UNTYPED, it commits to needed_kind and
 * succeeds (this is the actual fix for the create-then-timeline-signal gap,
 * kmd_syncobj.h's "OBJECT MODEL -- REVISED"); if obj is already the OTHER
 * kind, it fails exactly as a plain `kind != needed_kind` check always did.
 * So ensure_kind() is a strict generalization of the old check, not a new
 * permissiveness -- every existing "wrong kind" rejection this module
 * documented and tested before this change still rejects, unchanged.
 *
 * The one genuinely new judgment call is what a ZERO point against a still-
 * UNTYPED handle means in transfer()/wait_begin() (propagate()'s src_ok and
 * evaluate()'s satisfied checks, both below): zero is a STRUCTURALLY valid
 * point for either eventual kind (mandatory-zero for BINARY; the documented
 * always-satisfied no-op for TIMELINE, vk_drm_syncobj.c:307-312), so it
 * cannot be used to decide which kind was meant, and this module does NOT
 * guess. Per this project's fail-closed rule, the conservative reading wins:
 * an UNTYPED object is treated exactly like an unsignaled BINARY one (i.e.
 * `kind != TIMELINE` rather than `kind == BINARY` is the satisfied-check's
 * condition throughout) until something ELSE commits it one way or the
 * other. This never contradicts a later commitment: once ensure_kind() does
 * fix the kind, evaluation of that object always goes through the branch
 * for its now-real kind from then on, and if it turns out to be TIMELINE,
 * "point 0 always satisfied" starts applying at that point, not
 * retroactively (nothing in this model rewinds time).
 */

static struct ntasi_kmd_syncobj_object_state *
get_object(struct ntasi_kmd_syncobj_store *store, uint32_t handle)
{
    struct ntasi_kmd_syncobj_object_state *obj;

    if (store == NULL || handle == 0 || handle > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return NULL;

    obj = &store->objects[handle - 1];
    return obj->in_use ? obj : NULL;
}

static const struct ntasi_kmd_syncobj_object_state *
get_object_const(const struct ntasi_kmd_syncobj_store *store, uint32_t handle)
{
    const struct ntasi_kmd_syncobj_object_state *obj;

    if (store == NULL || handle == 0 || handle > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return NULL;

    obj = &store->objects[handle - 1];
    return obj->in_use ? obj : NULL;
}

/* Commit an UNTYPED object to `needed` on first kind-implying use, or
 * confirm an already-typed object matches. Returns false (leaving obj
 * untouched) only when obj was already committed to the OTHER kind -- the
 * genuinely contradictory case every caller below still rejects. See the
 * top-of-file "LAZY KIND COMMITMENT" note. */
static bool ensure_kind(struct ntasi_kmd_syncobj_object_state *obj,
                         enum ntasi_kmd_syncobj_kind needed)
{
    if (obj->kind == NTASI_KMD_SYNCOBJ_UNTYPED) {
        obj->kind = needed;
        return true;
    }
    return obj->kind == needed;
}

/* Repeatedly resolve edges whose source is now satisfied, cascading through
 * chains, until nothing changes. See top-of-file note. */
static void propagate(struct ntasi_kmd_syncobj_store *store)
{
    bool changed = true;

    while (changed) {
        changed = false;

        for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_EDGES; i++) {
            struct ntasi_kmd_syncobj_edge_state *e = &store->edges[i];
            struct ntasi_kmd_syncobj_object_state *src, *dst;
            bool src_ok;
            bool src_failed;

            if (!e->in_use)
                continue;

            src = get_object(store, e->src_handle);
            if (src == NULL) {
                /* Source destroyed mid-flight: this edge can never resolve. */
                e->in_use = false;
                continue;
            }

            /* `!= TIMELINE` (not `== BINARY`) so an UNTYPED src -- nothing
             * has committed its kind yet -- is treated exactly like an
             * unsignaled BINARY one: not satisfied until something ELSE
             * signals it. See top-of-file "LAZY KIND COMMITMENT". */
            src_ok = (src->kind != NTASI_KMD_SYNCOBJ_TIMELINE)
                         ? src->binary_signaled
                         : (e->src_point == 0 || e->src_point <= src->signaled_point);
            if (!src_ok)
                continue;
            src_failed = src->kind != NTASI_KMD_SYNCOBJ_TIMELINE
                             ? src->binary_failed
                             : (e->src_point != 0 && src->timeline_failed &&
                                e->src_point >= src->failed_point);

            dst = get_object(store, e->dst_handle);
            if (dst != NULL) {
                if (dst->kind != NTASI_KMD_SYNCOBJ_TIMELINE) {
                    dst->binary_signaled = true;
                    dst->binary_failed = src_failed;
                } else {
                    if (e->dst_point > dst->signaled_point)
                        dst->signaled_point = e->dst_point;
                    if (src_failed && e->dst_point != 0 &&
                        (!dst->timeline_failed ||
                         e->dst_point < dst->failed_point)) {
                        dst->timeline_failed = true;
                        dst->failed_point = e->dst_point;
                    }
                }
            }

            e->in_use = false;
            changed = true;
        }
    }
}

void ntasi_kmd_syncobj_store_init(struct ntasi_kmd_syncobj_store *store)
{
    if (store == NULL)
        return;

    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_OBJECTS; i++)
        store->objects[i].in_use = false;
    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_EDGES; i++)
        store->edges[i].in_use = false;
    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_WAITERS; i++)
        store->waiters[i].in_use = false;
    store->clock = 0;
}

int ntasi_kmd_syncobj_create(struct ntasi_kmd_syncobj_store *store,
                              enum ntasi_kmd_syncobj_kind kind, uint32_t flags,
                              uint32_t *out_handle)
{
    if (store == NULL || out_handle == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if (kind != NTASI_KMD_SYNCOBJ_BINARY && kind != NTASI_KMD_SYNCOBJ_TIMELINE &&
        kind != NTASI_KMD_SYNCOBJ_UNTYPED)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if ((flags & ~(uint32_t)NTASI_KMD_SYNCOBJ_CREATE_SIGNALED) != 0)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    /* CREATE_SIGNALED only makes sense for BINARY usage: a timeline's
     * initial value is applied via timeline_signal instead
     * (vk_drm_syncobj.c:54-56,64-71) -- so an explicit kind of TIMELINE
     * combined with CREATE_SIGNALED is a genuinely contradictory request,
     * rejected exactly as before. UNTYPED + CREATE_SIGNALED is legal: the
     * flag itself IS a kind-implying operation embedded in create() (see
     * below), so it is allowed through here and resolved when the object is
     * actually initialized. */
    if ((flags & NTASI_KMD_SYNCOBJ_CREATE_SIGNALED) != 0 && kind == NTASI_KMD_SYNCOBJ_TIMELINE)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_OBJECTS; i++) {
        if (store->objects[i].in_use)
            continue;

        store->objects[i].in_use = true;
        /* CREATE_SIGNALED commits UNTYPED to BINARY on the spot (VERIFIED
         * vk_drm_syncobj_init: real callers only ever set this flag for a
         * binary-intended object, never a timeline one -- kmd_syncobj.h's
         * NTASI_KMD_SYNCOBJ_CREATE_SIGNALED comment). Otherwise the
         * requested kind (possibly UNTYPED) is stored as-is. */
        store->objects[i].kind =
            (flags & NTASI_KMD_SYNCOBJ_CREATE_SIGNALED) != 0 ? NTASI_KMD_SYNCOBJ_BINARY : kind;
        store->objects[i].binary_signaled = (flags & NTASI_KMD_SYNCOBJ_CREATE_SIGNALED) != 0;
        store->objects[i].binary_failed = false;
        store->objects[i].binary_output_attached = false;
        store->objects[i].signaled_point = 0;
        store->objects[i].submitted_point = 0;
        store->objects[i].timeline_failed = false;
        store->objects[i].failed_point = 0;
        store->objects[i].submission_refs = 0;

        *out_handle = i + 1;
        store->clock++;
        return NTASI_KMD_SYNCOBJ_OK;
    }

    return NTASI_KMD_SYNCOBJ_ERR_NO_SPACE;
}

int ntasi_kmd_syncobj_destroy(struct ntasi_kmd_syncobj_store *store, uint32_t handle)
{
    struct ntasi_kmd_syncobj_object_state *obj = get_object(store, handle);

    if (obj == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
    if (obj->submission_refs != 0)
        return NTASI_KMD_SYNCOBJ_ERR_BUSY;
    /* This bounded model cannot unlink a numeric handle while retaining a
     * separate fence object for a pending waiter. Refuse reuse until every
     * registered wait drops its reference, preventing a cross-client create
     * from making an old waiter observe a new object at the same slot. */
    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_WAITERS; i++) {
        const struct ntasi_kmd_syncobj_waiter_state *waiter =
            &store->waiters[i];

        if (!waiter->in_use)
            continue;
        for (uint32_t j = 0; j < waiter->count; j++)
            if (waiter->points[j].handle == handle)
                return NTASI_KMD_SYNCOBJ_ERR_BUSY;
    }

    obj->in_use = false;

    /* Drop any pending transfer edge that referenced this handle either
     * way: as a destroyed source it can never resolve, as a destroyed
     * destination it is moot. */
    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_EDGES; i++) {
        struct ntasi_kmd_syncobj_edge_state *e = &store->edges[i];

        if (e->in_use && (e->dst_handle == handle || e->src_handle == handle))
            e->in_use = false;
    }

    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_signal(struct ntasi_kmd_syncobj_store *store, uint32_t handle)
{
    struct ntasi_kmd_syncobj_object_state *obj = get_object(store, handle);

    if (obj == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
    if (!ensure_kind(obj, NTASI_KMD_SYNCOBJ_BINARY))
        return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;

    obj->binary_signaled = true;
    obj->binary_failed = false;
    obj->binary_output_attached = false;
    propagate(store);
    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_reset(struct ntasi_kmd_syncobj_store *store, uint32_t handle)
{
    struct ntasi_kmd_syncobj_object_state *obj = get_object(store, handle);

    if (obj == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
    if (!ensure_kind(obj, NTASI_KMD_SYNCOBJ_BINARY))
        return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;

    obj->binary_signaled = false;
    obj->binary_failed = false;
    /* Vulkan consumes a submitted binary wait by resetting the handle after
     * the consumer has captured the producer's immutable fence payload.  The
     * producer reference remains live, but it no longer names this current
     * handle payload. */
    obj->binary_output_attached = false;
    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_submit(struct ntasi_kmd_syncobj_store *store, uint32_t handle,
                              uint64_t point)
{
    const struct ntasi_kmd_syncobj_point request = {
        .handle = handle,
        .point = point,
    };

    return ntasi_kmd_syncobj_submit_many(store, &request, 1);
}

int ntasi_kmd_syncobj_submit_many(struct ntasi_kmd_syncobj_store *store,
                                   const struct ntasi_kmd_syncobj_point *points,
                                   uint32_t count)
{
    uint32_t i;

    if (store == NULL || points == NULL || count == 0 ||
        count > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    /* Validation pass is deliberately mutation-free.  In particular, an
     * UNTYPED object is not committed to TIMELINE until every later element
     * has also passed, which makes the batch all-or-nothing. */
    for (i = 0; i < count; i++) {
        const struct ntasi_kmd_syncobj_object_state *obj =
            get_object_const(store, points[i].handle);

        if (obj == NULL)
            return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
        if (obj->kind == NTASI_KMD_SYNCOBJ_BINARY)
            return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;
    }

    for (i = 0; i < count; i++) {
        struct ntasi_kmd_syncobj_object_state *obj =
            get_object(store, points[i].handle);

        /* The preflight above proved this cannot fail. */
        (void)ensure_kind(obj, NTASI_KMD_SYNCOBJ_TIMELINE);
        if (points[i].point > obj->submitted_point)
            obj->submitted_point = points[i].point;
    }

    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

#define NTASI_KMD_OUTPUT_TX_PREPARED 1u
#define NTASI_KMD_OUTPUT_TX_APPLIED 2u

int ntasi_kmd_syncobj_output_prepare(
    const struct ntasi_kmd_syncobj_store *store,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t count,
    struct ntasi_kmd_syncobj_output_transaction *transaction)
{
    uint32_t i;

    if (store == NULL || outputs == NULL || transaction == NULL ||
        count == 0 || count > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    /* Mutation-free preflight, including duplicate-handle kind agreement. */
    for (i = 0; i < count; i++) {
        const struct ntasi_kmd_syncobj_object_state *object =
            get_object_const(store, outputs[i].handle);
        uint32_t j;

        if ((outputs[i].kind != NTASI_KMD_SYNCOBJ_BINARY &&
             outputs[i].kind != NTASI_KMD_SYNCOBJ_TIMELINE) ||
            (outputs[i].kind == NTASI_KMD_SYNCOBJ_BINARY &&
             outputs[i].point != 0))
            return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
        if (object == NULL)
            return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
        if (object->kind != NTASI_KMD_SYNCOBJ_UNTYPED &&
            object->kind != outputs[i].kind)
            return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;
        if (object->submission_refs == UINT32_MAX)
            return NTASI_KMD_SYNCOBJ_ERR_NO_SPACE;
        for (j = 0; j < i; j++) {
            if (outputs[j].handle == outputs[i].handle &&
                outputs[j].kind != outputs[i].kind)
                return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;
        }
    }

    memset(transaction, 0, sizeof(*transaction));
    transaction->before_clock = store->clock;
    for (i = 0; i < count; i++) {
        uint32_t slot = outputs[i].handle - 1u;
        uint32_t record_index;
        struct ntasi_kmd_syncobj_output_tx_record *record = NULL;

        for (record_index = 0;
             record_index < transaction->record_count; record_index++) {
            if (transaction->records[record_index].slot == slot) {
                record = &transaction->records[record_index];
                break;
            }
        }
        if (record == NULL) {
            record = &transaction->records[transaction->record_count++];
            record->slot = slot;
            record->before = store->objects[slot];
            record->after = record->before;
            record->after.kind = outputs[i].kind;
            record->after.submission_refs++;
        }
        if (outputs[i].kind == NTASI_KMD_SYNCOBJ_BINARY) {
            record->after.binary_signaled = false;
            record->after.binary_failed = false;
            record->after.binary_output_attached = true;
        } else if (outputs[i].point > record->after.submitted_point) {
            record->after.submitted_point = outputs[i].point;
        }
    }
    transaction->state = NTASI_KMD_OUTPUT_TX_PREPARED;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_output_apply(
    struct ntasi_kmd_syncobj_store *store,
    struct ntasi_kmd_syncobj_output_transaction *transaction)
{
    uint32_t i;

    if (store == NULL || transaction == NULL ||
        transaction->state != NTASI_KMD_OUTPUT_TX_PREPARED ||
        transaction->record_count == 0 ||
        transaction->record_count > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if (store->clock != transaction->before_clock)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    for (i = 0; i < transaction->record_count; i++) {
        const struct ntasi_kmd_syncobj_output_tx_record *record =
            &transaction->records[i];

        if (record->slot >= NTASI_KMD_SYNCOBJ_MAX_OBJECTS ||
            memcmp(&store->objects[record->slot], &record->before,
                   sizeof(record->before)) != 0)
            return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    }
    for (i = 0; i < transaction->record_count; i++) {
        const struct ntasi_kmd_syncobj_output_tx_record *record =
            &transaction->records[i];

        store->objects[record->slot] = record->after;
    }
    store->clock++;
    transaction->state = NTASI_KMD_OUTPUT_TX_APPLIED;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_output_rollback(
    struct ntasi_kmd_syncobj_store *store,
    struct ntasi_kmd_syncobj_output_transaction *transaction)
{
    uint32_t i;

    if (store == NULL || transaction == NULL ||
        transaction->state != NTASI_KMD_OUTPUT_TX_APPLIED ||
        store->clock != transaction->before_clock + UINT64_C(1))
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    for (i = 0; i < transaction->record_count; i++) {
        const struct ntasi_kmd_syncobj_output_tx_record *record =
            &transaction->records[i];

        if (record->slot >= NTASI_KMD_SYNCOBJ_MAX_OBJECTS ||
            memcmp(&store->objects[record->slot], &record->after,
                   sizeof(record->after)) != 0)
            return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    }
    for (i = 0; i < transaction->record_count; i++) {
        const struct ntasi_kmd_syncobj_output_tx_record *record =
            &transaction->records[i];

        store->objects[record->slot] = record->before;
    }
    store->clock = transaction->before_clock;
    transaction->state = NTASI_KMD_OUTPUT_TX_PREPARED;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_output_commit(
    struct ntasi_kmd_syncobj_output_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_KMD_OUTPUT_TX_APPLIED)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_output_abort(
    struct ntasi_kmd_syncobj_output_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_KMD_OUTPUT_TX_PREPARED)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    memset(transaction, 0, sizeof(*transaction));
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_output_signal_many(
    struct ntasi_kmd_syncobj_store *store,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t count)
{
    return ntasi_kmd_syncobj_output_complete_many(
        store, outputs, count, true);
}

int ntasi_kmd_syncobj_output_complete_many(
    struct ntasi_kmd_syncobj_store *store,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t count,
    bool succeeded)
{
    uint32_t i;

    if (store == NULL || outputs == NULL || count == 0 ||
        count > NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    for (i = 0; i < count; i++) {
        const struct ntasi_kmd_syncobj_object_state *object =
            get_object_const(store, outputs[i].handle);
        uint32_t j;
        bool duplicate = false;

        if ((outputs[i].kind != NTASI_KMD_SYNCOBJ_BINARY &&
             outputs[i].kind != NTASI_KMD_SYNCOBJ_TIMELINE) ||
            (outputs[i].kind == NTASI_KMD_SYNCOBJ_BINARY &&
             outputs[i].point != 0))
            return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
        if (object == NULL)
            return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
        if (object->kind != outputs[i].kind)
            return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;
        for (j = 0; j < i; j++) {
            if (outputs[j].handle == outputs[i].handle) {
                if (outputs[j].kind != outputs[i].kind)
                    return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;
                duplicate = true;
            }
        }
        if (!duplicate && object->submission_refs == 0)
            return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    }
    for (i = 0; i < count; i++) {
        struct ntasi_kmd_syncobj_object_state *object =
            get_object(store, outputs[i].handle);
        uint32_t j;
        bool duplicate = false;

        for (j = 0; j < i; j++)
            if (outputs[j].handle == outputs[i].handle)
                duplicate = true;

        if (outputs[i].kind == NTASI_KMD_SYNCOBJ_BINARY) {
            /* RESET can replace the handle's current payload after a
             * consumer has retained this producer's immutable async fence.
             * Finish the retained reference either way, but never resurrect
             * or fail the replacement handle payload. */
            if (object->binary_output_attached) {
                object->binary_signaled = true;
                object->binary_failed = !succeeded;
            }
            object->binary_output_attached = false;
        } else {
            if (outputs[i].point > object->submitted_point)
                object->submitted_point = outputs[i].point;
            if (outputs[i].point > object->signaled_point)
                object->signaled_point = outputs[i].point;
            if (!succeeded && outputs[i].point != 0 &&
                (!object->timeline_failed ||
                 outputs[i].point < object->failed_point)) {
                object->timeline_failed = true;
                object->failed_point = outputs[i].point;
            }
        }
        if (!duplicate)
            object->submission_refs--;
    }
    propagate(store);
    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_is_signaled(
    const struct ntasi_kmd_syncobj_store *store,
    enum ntasi_kmd_syncobj_kind kind, uint32_t handle, uint64_t point,
    bool *out_signaled)
{
    const struct ntasi_kmd_syncobj_object_state *object;

    if (store == NULL || out_signaled == NULL ||
        (kind != NTASI_KMD_SYNCOBJ_BINARY &&
         kind != NTASI_KMD_SYNCOBJ_TIMELINE) ||
        (kind == NTASI_KMD_SYNCOBJ_BINARY && point != 0))
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    object = get_object_const(store, handle);
    if (object == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
    if (object->kind != NTASI_KMD_SYNCOBJ_UNTYPED &&
        object->kind != kind)
        return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;
    if (kind == NTASI_KMD_SYNCOBJ_BINARY)
        *out_signaled = object->binary_signaled;
    else
        *out_signaled = point == 0 || object->signaled_point >= point;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_timeline_signal(struct ntasi_kmd_syncobj_store *store, uint32_t handle,
                                       uint64_t point)
{
    struct ntasi_kmd_syncobj_object_state *obj = get_object(store, handle);

    if (obj == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
    /* THE fix for hk_queue.c:976,985-990: `obj` was just created UNTYPED
     * (agxkmd's ioctl_sync.c passes NTASI_KMD_SYNCOBJ_UNTYPED for every real
     * SYNCOBJ_CREATE now), so this ensure_kind() commits it to TIMELINE
     * instead of rejecting it -- see kmd_syncobj.h "OBJECT MODEL --
     * REVISED". */
    if (!ensure_kind(obj, NTASI_KMD_SYNCOBJ_TIMELINE))
        return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;

    if (point > obj->submitted_point)
        obj->submitted_point = point;
    if (point > obj->signaled_point)
        obj->signaled_point = point;

    propagate(store);
    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_query(const struct ntasi_kmd_syncobj_store *store, uint32_t handle,
                             uint32_t flags, uint64_t *out_point)
{
    const struct ntasi_kmd_syncobj_object_state *obj;

    if (store == NULL || out_point == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if ((flags & ~(uint32_t)NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED) != 0)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    obj = get_object_const(store, handle);
    if (obj == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
    /* Deliberately NOT ensure_kind(): `store` is const here (query() is a
     * pure read of existing state, kmd_syncobj.h's own design note), so an
     * UNTYPED handle cannot be committed by this call -- it is rejected
     * with ERR_WRONG_KIND rather than guessed at. See kmd_syncobj.h's
     * ntasi_kmd_syncobj_query() doc comment for why no VERIFIED caller
     * needs this to succeed. */
    if (obj->kind != NTASI_KMD_SYNCOBJ_TIMELINE)
        return NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND;

    *out_point = (flags & NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED) ? obj->submitted_point
                                                                   : obj->signaled_point;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_transfer(struct ntasi_kmd_syncobj_store *store, uint32_t dst_handle,
                                uint64_t dst_point, uint32_t src_handle, uint64_t src_point,
                                uint32_t flags)
{
    struct ntasi_kmd_syncobj_object_state *dst, *src;
    uint32_t slot = NTASI_KMD_SYNCOBJ_MAX_EDGES;

    if (store == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if (flags != 0)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    dst = get_object(store, dst_handle);
    src = get_object(store, src_handle);
    if (dst == NULL || src == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;

    /* A nonzero point is structurally meaningless for BINARY, so it is
     * itself a kind-implying use: commit an UNTYPED dst/src to TIMELINE, or
     * reject if either is already committed to BINARY -- same ERR_ARGUMENT
     * (not ERR_WRONG_KIND) this always returned for that structural
     * mismatch. A zero point commits nothing either way (see top-of-file
     * "LAZY KIND COMMITMENT"). */
    if (dst_point != 0 && !ensure_kind(dst, NTASI_KMD_SYNCOBJ_TIMELINE))
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if (src_point != 0 && !ensure_kind(src, NTASI_KMD_SYNCOBJ_TIMELINE))
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    /* transfer() materializes dst_point immediately: hk ties an out-fence's
     * point to the queue timeline's value at submit time, before that value
     * has actually been reached (hk_queue.c:72-73). */
    if (dst->kind == NTASI_KMD_SYNCOBJ_TIMELINE && dst_point > dst->submitted_point)
        dst->submitted_point = dst_point;

    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_EDGES; i++) {
        if (!store->edges[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == NTASI_KMD_SYNCOBJ_MAX_EDGES)
        return NTASI_KMD_SYNCOBJ_ERR_NO_SPACE;

    store->edges[slot].in_use = true;
    store->edges[slot].dst_handle = dst_handle;
    store->edges[slot].dst_point = dst_point;
    store->edges[slot].src_handle = src_handle;
    store->edges[slot].src_point = src_point;

    propagate(store);
    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

/* Re-evaluate a registered waiter against the store's CURRENT state. Read-
 * only: propagation already happened eagerly inside signal()/
 * timeline_signal()/transfer(), so this never needs to mutate anything. */
static void evaluate(const struct ntasi_kmd_syncobj_store *store,
                      const struct ntasi_kmd_syncobj_waiter_state *w,
                      enum ntasi_kmd_syncobj_wait_result *out_result, uint32_t *out_first_index)
{
    bool wait_all = (w->flags & NTASI_KMD_SYNCOBJ_WAIT_ALL) != 0;
    bool wait_for_submit = (w->flags & NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT) != 0;
    bool wait_available = (w->flags & NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE) != 0;
    bool any_satisfied = false, any_failed = false, found_first = false;
    uint32_t first_index = 0, unsatisfied = 0, enoent_blockers = 0;

    for (uint32_t i = 0; i < w->count; i++) {
        const struct ntasi_kmd_syncobj_object_state *obj =
            get_object_const(store, w->points[i].handle);
        bool satisfied;
        bool failed = false;
        bool enoent = false;

        if (obj == NULL) {
            /* Handle destroyed mid-wait: can never be satisfied. */
            satisfied = false;
            enoent = true;
        } else if (obj->kind != NTASI_KMD_SYNCOBJ_TIMELINE) {
            /* `!= TIMELINE` (not `== BINARY`): an UNTYPED handle only
             * reaches here at point 0 (wait_begin() below commits any
             * nonzero point to TIMELINE before evaluate() ever runs), and
             * is treated exactly like an unsignaled BINARY handle -- see
             * top-of-file "LAZY KIND COMMITMENT". */
            satisfied = wait_available ?
                (obj->binary_signaled || obj->submission_refs != 0) :
                obj->binary_signaled;
            failed = obj->binary_signaled && obj->binary_failed;
        } else {
            satisfied = (w->points[i].point == 0) ||
                (w->points[i].point <=
                    (wait_available ? obj->submitted_point :
                                      obj->signaled_point));
            if (!satisfied && w->points[i].point > obj->submitted_point &&
                !wait_for_submit && !wait_available)
                enoent = true;
            failed = w->points[i].point != 0 && obj->timeline_failed &&
                w->points[i].point >= obj->failed_point;
        }

        if (satisfied) {
            any_satisfied = true;
            if (failed)
                any_failed = true;
            if (!found_first) {
                first_index = i;
                found_first = true;
            }
        } else {
            unsatisfied++;
            if (enoent)
                enoent_blockers++;
        }
    }

    if (wait_all) {
        if (any_failed) {
            *out_result = NTASI_KMD_SYNCOBJ_WAIT_FAILED;
            return;
        }
        if (unsatisfied == 0) {
            *out_result = NTASI_KMD_SYNCOBJ_WAIT_SATISFIED;
            if (out_first_index)
                *out_first_index = 0; /* undefined-but-defined for WAIT_ALL, drm.h:934 */
            return;
        }
        if (enoent_blockers > 0) {
            *out_result = NTASI_KMD_SYNCOBJ_WAIT_ENOENT;
            return;
        }
    } else {
        if (any_failed) {
            *out_result = NTASI_KMD_SYNCOBJ_WAIT_FAILED;
            return;
        }
        if (any_satisfied) {
            *out_result = NTASI_KMD_SYNCOBJ_WAIT_SATISFIED;
            if (out_first_index)
                *out_first_index = first_index;
            return;
        }
        if (enoent_blockers == w->count) {
            *out_result = NTASI_KMD_SYNCOBJ_WAIT_ENOENT;
            return;
        }
    }

    if (w->deadline_tick != NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE && store->clock >= w->deadline_tick) {
        *out_result = NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT;
        return;
    }

    *out_result = NTASI_KMD_SYNCOBJ_WAIT_PENDING;
}

int ntasi_kmd_syncobj_wait_begin(struct ntasi_kmd_syncobj_store *store,
                                  const struct ntasi_kmd_syncobj_point *points, uint32_t count,
                                  uint32_t flags, uint64_t deadline_tick, uint32_t *out_waiter_id,
                                  enum ntasi_kmd_syncobj_wait_result *out_result,
                                  uint32_t *out_first_index)
{
    struct ntasi_kmd_syncobj_waiter_state *w;
    uint32_t slot = NTASI_KMD_SYNCOBJ_MAX_WAITERS;

    if (store == NULL || points == NULL || count == 0 ||
        count > NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS || out_waiter_id == NULL || out_result == NULL)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    if ((flags & ~(uint32_t)(NTASI_KMD_SYNCOBJ_WAIT_ALL |
                            NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT |
                            NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE)) != 0)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    /* Non-const lookup (store itself is already non-const here, unlike
     * query()): a nonzero point is a kind-implying use, exactly like
     * transfer()'s dst/src_point above -- commits an UNTYPED handle to
     * TIMELINE, or rejects (ERR_ARGUMENT, unchanged) against an
     * already-BINARY one. A zero point commits nothing either way. */
    for (uint32_t i = 0; i < count; i++) {
        struct ntasi_kmd_syncobj_object_state *obj = get_object(store, points[i].handle);

        if (obj == NULL)
            return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;
        if (points[i].point != 0 && !ensure_kind(obj, NTASI_KMD_SYNCOBJ_TIMELINE))
            return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
    }

    for (uint32_t i = 0; i < NTASI_KMD_SYNCOBJ_MAX_WAITERS; i++) {
        if (!store->waiters[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == NTASI_KMD_SYNCOBJ_MAX_WAITERS)
        return NTASI_KMD_SYNCOBJ_ERR_NO_SPACE;

    w = &store->waiters[slot];
    w->in_use = true;
    w->count = count;
    for (uint32_t i = 0; i < count; i++)
        w->points[i] = points[i];
    w->flags = flags;
    w->deadline_tick = deadline_tick;

    *out_waiter_id = slot + 1;
    evaluate(store, w, out_result, out_first_index);
    store->clock++;
    return NTASI_KMD_SYNCOBJ_OK;
}

int ntasi_kmd_syncobj_wait_poll(struct ntasi_kmd_syncobj_store *store, uint32_t waiter_id,
                                 enum ntasi_kmd_syncobj_wait_result *out_result,
                                 uint32_t *out_first_index)
{
    struct ntasi_kmd_syncobj_waiter_state *w;

    if (store == NULL || out_result == NULL || waiter_id == 0 ||
        waiter_id > NTASI_KMD_SYNCOBJ_MAX_WAITERS)
        return NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;

    w = &store->waiters[waiter_id - 1];
    if (!w->in_use)
        return NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND;

    evaluate(store, w, out_result, out_first_index);
    return NTASI_KMD_SYNCOBJ_OK;
}

void ntasi_kmd_syncobj_wait_cancel(struct ntasi_kmd_syncobj_store *store, uint32_t waiter_id)
{
    if (store == NULL || waiter_id == 0 || waiter_id > NTASI_KMD_SYNCOBJ_MAX_WAITERS)
        return;

    store->waiters[waiter_id - 1].in_use = false;
}

uint64_t ntasi_kmd_syncobj_clock(const struct ntasi_kmd_syncobj_store *store)
{
    return store ? store->clock : 0;
}

void ntasi_kmd_syncobj_advance(struct ntasi_kmd_syncobj_store *store, uint64_t ticks)
{
    if (store)
        store->clock += ticks;
}
