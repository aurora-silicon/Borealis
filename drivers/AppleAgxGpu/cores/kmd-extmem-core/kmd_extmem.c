/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "kmd_extmem.h"

/*
 * Implementation notes (design rationale not repeated in the header).
 *
 * TWO LIVENESS RULES, one per handle_class, both evaluated by
 * maybe_free_payload() after every mutating call that could have made a
 * payload unreachable:
 *
 *   NT:  alive <=> (nt_handle_refs > 0) || (import_refs > 0)
 *   KMT: alive <=> source_alive       || (import_refs > 0)
 *
 * NT's own handle VALUE is itself a reference (capabilities.adoc: "It owns
 * a reference..."), so nt_handle_refs (one per open handle row: the
 * export's own row plus each duplicate()) participates directly. KMT's
 * handle value is explicitly NOT a reference (capabilities.adoc: "It does
 * not own a reference..."), so KMT liveness never consults a handle-row
 * count at all -- only `source_alive` (has the object this was exported
 * from been destroyed yet?) and `import_refs` (do any importers still hold
 * a local reference?) matter. This is exactly what makes
 * ntasi_kmd_extmem_notify_object_destroyed() a no-op for NT and a real
 * (possibly immediate) invalidation for KMT.
 *
 * When a payload dies, every handle row and import token that still points
 * at it is freed in the same pass -- there is never a dangling in_use row
 * pointing at a freed payload for a test (or a real caller) to trip over.
 */

static struct ntasi_kmd_extmem_payload_state *
get_payload(struct ntasi_kmd_extmem_store *store, uint32_t index)
{
    if (store == NULL || index >= NTASI_KMD_EXTMEM_MAX_PAYLOADS)
        return NULL;
    return store->payloads[index].in_use ? &store->payloads[index] : NULL;
}

static struct ntasi_kmd_extmem_handle_state *
get_handle_row(struct ntasi_kmd_extmem_store *store, uint32_t handle)
{
    if (store == NULL || handle == 0 || handle > NTASI_KMD_EXTMEM_MAX_HANDLES)
        return NULL;
    return store->handles[handle - 1].in_use ? &store->handles[handle - 1] : NULL;
}

static struct ntasi_kmd_extmem_import_state *
get_import_row(struct ntasi_kmd_extmem_store *store, uint32_t token)
{
    if (store == NULL || token == 0 || token > NTASI_KMD_EXTMEM_MAX_IMPORTS)
        return NULL;
    return store->imports[token - 1].in_use ? &store->imports[token - 1] : NULL;
}

/* Find a live payload matching (kind, object_id, vk_handle_type), or NULL.
 * Used by export() to detect an existing NT export (-> ERR_ALREADY_EXPORTED)
 * or an existing KMT payload (-> idempotent return). */
static uint32_t
find_payload_index(const struct ntasi_kmd_extmem_store *store, enum ntasi_kmd_extmem_kind kind,
                    uint32_t object_id, enum ntasi_kmd_extmem_vk_handle_type vk_handle_type,
                    bool *out_found)
{
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_PAYLOADS; i++) {
        const struct ntasi_kmd_extmem_payload_state *p = &store->payloads[i];

        if (p->in_use && p->kind == kind && p->object_id == object_id &&
            p->vk_handle_type == vk_handle_type) {
            *out_found = true;
            return i;
        }
    }
    *out_found = false;
    return 0;
}

/* Find the (assumed unique) live handle row pointing at payload_index. KMT
 * payloads have exactly one by construction (export() reuses instead of
 * minting a second); NT payloads may have several, in which case the FIRST
 * one found is returned -- only used internally by export()'s KMT
 * idempotent-return path, where uniqueness is guaranteed. */
static uint32_t
find_handle_for_payload(const struct ntasi_kmd_extmem_store *store, uint32_t payload_index,
                         bool *out_found)
{
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_HANDLES; i++) {
        if (store->handles[i].in_use && store->handles[i].payload_index == payload_index) {
            *out_found = true;
            return i;
        }
    }
    *out_found = false;
    return 0;
}

/* Free every handle row / import token pointing at payload_index, then the
 * payload itself. */
static void
free_payload_and_dependents(struct ntasi_kmd_extmem_store *store, uint32_t payload_index)
{
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_HANDLES; i++) {
        if (store->handles[i].in_use && store->handles[i].payload_index == payload_index)
            store->handles[i].in_use = false;
    }
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_IMPORTS; i++) {
        if (store->imports[i].in_use && store->imports[i].payload_index == payload_index)
            store->imports[i].in_use = false;
    }
    store->payloads[payload_index].in_use = false;
}

static void
maybe_free_payload(struct ntasi_kmd_extmem_store *store, uint32_t payload_index)
{
    struct ntasi_kmd_extmem_payload_state *p = &store->payloads[payload_index];
    bool alive;

    if (!p->in_use)
        return;

    alive = (p->handle_class == NTASI_KMD_EXTMEM_CLASS_NT)
                ? (p->nt_handle_refs > 0 || p->import_refs > 0)
                : (p->source_alive || p->import_refs > 0);

    if (!alive)
        free_payload_and_dependents(store, payload_index);
}

enum ntasi_kmd_extmem_handle_class
ntasi_kmd_extmem_handle_class_of(enum ntasi_kmd_extmem_vk_handle_type vk_handle_type)
{
    if (vk_handle_type == NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT)
        return NTASI_KMD_EXTMEM_CLASS_KMT;
    return NTASI_KMD_EXTMEM_CLASS_NT; /* OPAQUE_WIN32, D3D12_FENCE, and (fail-safe
                                        * default) anything out of range. */
}

void ntasi_kmd_extmem_store_init(struct ntasi_kmd_extmem_store *store)
{
    if (store == NULL)
        return;

    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_PAYLOADS; i++)
        store->payloads[i].in_use = false;
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_HANDLES; i++)
        store->handles[i].in_use = false;
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_IMPORTS; i++)
        store->imports[i].in_use = false;
}

int ntasi_kmd_extmem_export(struct ntasi_kmd_extmem_store *store, enum ntasi_kmd_extmem_kind kind,
                             uint32_t object_id, enum ntasi_kmd_extmem_vk_handle_type vk_handle_type,
                             uint32_t *out_handle)
{
    enum ntasi_kmd_extmem_handle_class class_;
    uint32_t existing_payload, slot, hslot;
    bool found;

    if (store == NULL || out_handle == NULL)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;
    if (kind != NTASI_KMD_EXTMEM_KIND_MEMORY && kind != NTASI_KMD_EXTMEM_KIND_SEMAPHORE)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;
    if (vk_handle_type != NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32 &&
        vk_handle_type != NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT &&
        vk_handle_type != NTASI_KMD_EXTMEM_VK_D3D12_FENCE)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;
    /* D3D12_FENCE_BIT has no memory equivalent in the Vulkan spec (VERIFIED:
     * VkExternalMemoryHandleTypeFlagBits has no D3D12_FENCE entry) and is
     * never requested for memory by DXVK or vkd3d-proton. */
    if (vk_handle_type == NTASI_KMD_EXTMEM_VK_D3D12_FENCE && kind != NTASI_KMD_EXTMEM_KIND_SEMAPHORE)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;

    class_ = ntasi_kmd_extmem_handle_class_of(vk_handle_type);

    existing_payload = find_payload_index(store, kind, object_id, vk_handle_type, &found);
    if (found) {
        if (class_ == NTASI_KMD_EXTMEM_CLASS_NT)
            return NTASI_KMD_EXTMEM_ERR_ALREADY_EXPORTED;

        /* KMT: idempotent -- return the existing (unique) handle value. */
        hslot = find_handle_for_payload(store, existing_payload, &found);
        if (!found)
            return NTASI_KMD_EXTMEM_ERR_NOT_FOUND; /* unreachable if invariants hold */
        *out_handle = hslot + 1;
        return NTASI_KMD_EXTMEM_OK;
    }

    slot = NTASI_KMD_EXTMEM_MAX_PAYLOADS;
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_PAYLOADS; i++) {
        if (!store->payloads[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == NTASI_KMD_EXTMEM_MAX_PAYLOADS)
        return NTASI_KMD_EXTMEM_ERR_NO_SPACE;

    hslot = NTASI_KMD_EXTMEM_MAX_HANDLES;
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_HANDLES; i++) {
        if (!store->handles[i].in_use) {
            hslot = i;
            break;
        }
    }
    if (hslot == NTASI_KMD_EXTMEM_MAX_HANDLES)
        return NTASI_KMD_EXTMEM_ERR_NO_SPACE;

    store->payloads[slot].in_use = true;
    store->payloads[slot].kind = kind;
    store->payloads[slot].object_id = object_id;
    store->payloads[slot].vk_handle_type = vk_handle_type;
    store->payloads[slot].handle_class = class_;
    store->payloads[slot].source_alive = true;
    store->payloads[slot].nt_handle_refs = (class_ == NTASI_KMD_EXTMEM_CLASS_NT) ? 1u : 0u;
    store->payloads[slot].import_refs = 0;

    store->handles[hslot].in_use = true;
    store->handles[hslot].payload_index = slot;

    *out_handle = hslot + 1;
    return NTASI_KMD_EXTMEM_OK;
}

int ntasi_kmd_extmem_import(struct ntasi_kmd_extmem_store *store, uint32_t handle,
                             enum ntasi_kmd_extmem_kind requested_kind,
                             enum ntasi_kmd_extmem_vk_handle_type requested_vk_handle_type,
                             uint32_t *out_object_id, uint32_t *out_import_token)
{
    struct ntasi_kmd_extmem_handle_state *hrow;
    struct ntasi_kmd_extmem_payload_state *p;
    uint32_t slot;

    if (store == NULL || out_object_id == NULL || out_import_token == NULL)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;

    hrow = get_handle_row(store, handle);
    if (hrow == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND;

    p = get_payload(store, hrow->payload_index);
    if (p == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND; /* unreachable if invariants hold */

    if (p->kind != requested_kind || p->vk_handle_type != requested_vk_handle_type)
        return NTASI_KMD_EXTMEM_ERR_WRONG_KIND;

    slot = NTASI_KMD_EXTMEM_MAX_IMPORTS;
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_IMPORTS; i++) {
        if (!store->imports[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == NTASI_KMD_EXTMEM_MAX_IMPORTS)
        return NTASI_KMD_EXTMEM_ERR_NO_SPACE;

    store->imports[slot].in_use = true;
    store->imports[slot].payload_index = hrow->payload_index;
    p->import_refs++;

    *out_object_id = p->object_id;
    *out_import_token = slot + 1;
    return NTASI_KMD_EXTMEM_OK;
}

int ntasi_kmd_extmem_import_release(struct ntasi_kmd_extmem_store *store, uint32_t import_token)
{
    struct ntasi_kmd_extmem_import_state *irow;
    struct ntasi_kmd_extmem_payload_state *p;
    uint32_t payload_index;

    irow = get_import_row(store, import_token);
    if (irow == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND;

    payload_index = irow->payload_index;
    p = get_payload(store, payload_index);
    irow->in_use = false;

    if (p == NULL)
        return NTASI_KMD_EXTMEM_OK; /* unreachable if invariants hold */

    p->import_refs--;
    maybe_free_payload(store, payload_index);
    return NTASI_KMD_EXTMEM_OK;
}

int ntasi_kmd_extmem_duplicate(struct ntasi_kmd_extmem_store *store, uint32_t handle,
                                uint32_t *out_new_handle)
{
    struct ntasi_kmd_extmem_handle_state *hrow;
    struct ntasi_kmd_extmem_payload_state *p;
    uint32_t slot;

    if (store == NULL || out_new_handle == NULL)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;

    hrow = get_handle_row(store, handle);
    if (hrow == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND;

    p = get_payload(store, hrow->payload_index);
    if (p == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND; /* unreachable if invariants hold */

    if (p->handle_class != NTASI_KMD_EXTMEM_CLASS_NT)
        return NTASI_KMD_EXTMEM_ERR_WRONG_KIND; /* KMT is "not compatible with any
                                                  * native APIs", including DuplicateHandle */

    slot = NTASI_KMD_EXTMEM_MAX_HANDLES;
    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_HANDLES; i++) {
        if (!store->handles[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == NTASI_KMD_EXTMEM_MAX_HANDLES)
        return NTASI_KMD_EXTMEM_ERR_NO_SPACE;

    store->handles[slot].in_use = true;
    store->handles[slot].payload_index = hrow->payload_index;
    p->nt_handle_refs++;

    *out_new_handle = slot + 1;
    return NTASI_KMD_EXTMEM_OK;
}

int ntasi_kmd_extmem_close(struct ntasi_kmd_extmem_store *store, uint32_t handle)
{
    struct ntasi_kmd_extmem_handle_state *hrow;
    struct ntasi_kmd_extmem_payload_state *p;
    uint32_t payload_index;

    hrow = get_handle_row(store, handle);
    if (hrow == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND; /* double close / unknown handle */

    p = get_payload(store, hrow->payload_index);
    if (p == NULL)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND; /* unreachable if invariants hold */

    if (p->handle_class != NTASI_KMD_EXTMEM_CLASS_NT)
        return NTASI_KMD_EXTMEM_ERR_WRONG_KIND; /* KMT-close-is-illegal; nothing
                                                  * touched -- checked before any
                                                  * mutation below */

    payload_index = hrow->payload_index;
    p->nt_handle_refs--;
    hrow->in_use = false;
    maybe_free_payload(store, payload_index);
    return NTASI_KMD_EXTMEM_OK;
}

void ntasi_kmd_extmem_notify_object_destroyed(struct ntasi_kmd_extmem_store *store,
                                               enum ntasi_kmd_extmem_kind kind, uint32_t object_id)
{
    if (store == NULL)
        return;

    for (uint32_t i = 0; i < NTASI_KMD_EXTMEM_MAX_PAYLOADS; i++) {
        struct ntasi_kmd_extmem_payload_state *p = &store->payloads[i];

        if (!p->in_use || p->kind != kind || p->object_id != object_id)
            continue;

        if (p->handle_class == NTASI_KMD_EXTMEM_CLASS_KMT) {
            p->source_alive = false;
            maybe_free_payload(store, i);
        }
        /* NT: documented no-op -- Issue 1, VK_KHR_external_memory_win32.adoc:
         * "Destroying the memory object will not destroy the handle or the
         * handle's reference to the underlying memory resource." */
    }
}

int ntasi_kmd_extmem_get_info(const struct ntasi_kmd_extmem_store *store, uint32_t handle,
                               enum ntasi_kmd_extmem_kind *out_kind, uint32_t *out_object_id,
                               enum ntasi_kmd_extmem_vk_handle_type *out_vk_handle_type,
                               enum ntasi_kmd_extmem_handle_class *out_handle_class,
                               uint32_t *out_refcount)
{
    const struct ntasi_kmd_extmem_handle_state *hrow;
    const struct ntasi_kmd_extmem_payload_state *p;

    if (store == NULL || handle == 0 || handle > NTASI_KMD_EXTMEM_MAX_HANDLES)
        return NTASI_KMD_EXTMEM_ERR_ARGUMENT;

    hrow = &store->handles[handle - 1];
    if (!hrow->in_use)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND;

    p = &store->payloads[hrow->payload_index];
    if (!p->in_use)
        return NTASI_KMD_EXTMEM_ERR_NOT_FOUND; /* unreachable if invariants hold */

    if (out_kind)
        *out_kind = p->kind;
    if (out_object_id)
        *out_object_id = p->object_id;
    if (out_vk_handle_type)
        *out_vk_handle_type = p->vk_handle_type;
    if (out_handle_class)
        *out_handle_class = p->handle_class;
    if (out_refcount)
        *out_refcount = p->nt_handle_refs + p->import_refs;

    return NTASI_KMD_EXTMEM_OK;
}
