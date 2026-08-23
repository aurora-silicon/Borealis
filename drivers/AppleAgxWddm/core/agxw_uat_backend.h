/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_UAT_BACKEND_H
#define AGXW_UAT_BACKEND_H

/*
 * Per-WDDM-device TTBR0 ownership over agx-uat-core.
 *
 * The portable VM table decides which ASID (1..63) a D3DKMT device owns.
 * This layer makes that identity physical: allocate one zeroed, contiguous,
 * 16 KiB L1 root, encode its ASID-tagged TTBR0 plus inherited kernel TTBR1,
 * publish both into the firmware TTBAT, and invalidate the ASID. Destruction
 * performs those actions in reverse and retains the root if unpublication
 * fails.
 *
 * The platform owns allocation, firmware handoff serialization, atomic TTBAT
 * writes and the architecture TLBI instruction. No WDK dependency here.
 */

#include <stddef.h>
#include <stdint.h>

#include "agx_uat.h"
#include "agxw_vm.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_uat_backend_status {
    AGXW_UAT_BACKEND_OK = 0,
    AGXW_UAT_BACKEND_ERR_ARGUMENT = -1,
    AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE = -2,
    AGXW_UAT_BACKEND_ERR_NOT_CONFIGURED = -3,
    AGXW_UAT_BACKEND_ERR_STATE = -4,
    AGXW_UAT_BACKEND_ERR_ROOT = -5,
    AGXW_UAT_BACKEND_ERR_PLATFORM = -6,
    AGXW_UAT_BACKEND_ERR_NOT_FOUND = -7,
    AGXW_UAT_BACKEND_ERR_BUSY = -8
};

enum agxw_uat_context_state {
    AGXW_UAT_CONTEXT_FREE = 0,
    AGXW_UAT_CONTEXT_PUBLISHED = 1
};

/* The CPU cookie is required because later BuildPagingBuffer work must be able
 * to write L1 descriptors. The platform cookie is allocator-private. */
struct agxw_uat_page {
    uint64_t physical_address;
    uint64_t cpu_cookie;
    uint64_t platform_cookie;
};

typedef int32_t (*agxw_uat_allocate_root_fn)(
    void *context,
    uint32_t vm_id,
    uint32_t level,
    struct agxw_uat_page *out_page);
typedef void (*agxw_uat_free_root_fn)(
    void *context,
    uint32_t vm_id,
    const struct agxw_uat_page *page);
typedef int32_t (*agxw_uat_publish_fn)(
    void *context,
    uint32_t vm_id,
    uint64_t ttbr0,
    uint64_t ttbr1);
typedef int32_t (*agxw_uat_unpublish_fn)(void *context, uint32_t vm_id);
typedef void (*agxw_uat_tlbi_fn)(void *context, uint32_t vm_id);

struct agxw_uat_platform_ops {
    void *context;
    agxw_uat_allocate_root_fn allocate_root;
    agxw_uat_free_root_fn free_root;
    agxw_uat_publish_fn publish;
    agxw_uat_unpublish_fn unpublish;
    agxw_uat_tlbi_fn tlbi_asid;
};

struct agxw_uat_context {
    struct agxw_uat_page root;
    uint64_t ttbr0;
    uint64_t ttbr1;
    uint32_t vm_id;
    uint8_t state;
    uint8_t root_owned;
};

struct agxw_uat_backend {
    struct agxw_uat_platform_ops ops;
    struct agxw_uat_context contexts[AGXW_VM_MAX_USER_CONTEXTS];
    uint64_t kernel_ttbr1_physical;
    uint32_t live_count;
    uint8_t kernel_root_configured;
};

void agxw_uat_backend_init(struct agxw_uat_backend *backend,
                           const struct agxw_uat_platform_ops *ops);

/* Called by the context-0 hardware stage after its inherited TTBR1 is ready.
 * Reconfiguration is refused while any user ASID is published. */
int agxw_uat_backend_configure_kernel_root(
    struct agxw_uat_backend *backend,
    uint64_t kernel_ttbr1_physical);
int agxw_uat_backend_unconfigure_kernel_root(
    struct agxw_uat_backend *backend);

int agxw_uat_backend_context_create(
    struct agxw_uat_backend *backend,
    uint32_t vm_id,
    int32_t *out_platform_status);
int agxw_uat_backend_context_destroy(
    struct agxw_uat_backend *backend,
    uint32_t vm_id,
    int32_t *out_platform_status);

/* Replace the temporary driver-owned TTBR0 with VidMm's physical root. The
 * old root is freed only after the new TTBAT pair is published and invalidated;
 * a failed publish leaves the complete old binding intact. Rebinding the same
 * physical root is idempotent. */
int agxw_uat_backend_context_set_root(
    struct agxw_uat_backend *backend,
    uint32_t vm_id,
    uint64_t root_physical_address,
    int32_t *out_platform_status);
int agxw_uat_backend_context_lookup(
    const struct agxw_uat_backend *backend,
    uint32_t vm_id,
    struct agxw_uat_context *out_context);

/* Validate every retained user-ASID record before a destructive GPU reset is
 * replayed. No platform callback runs and no ownership field changes. */
int agxw_uat_backend_replay_validate(
    const struct agxw_uat_backend *backend);
/* Materialize one exact sparse TTBAT pair. A FREE context returns zeros; a
 * PUBLISHED context returns its retained encoded pair after full validation. */
int agxw_uat_backend_replay_slot(
    const struct agxw_uat_backend *backend,
    uint32_t vm_id,
    uint64_t *out_ttbr0,
    uint64_t *out_ttbr1);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_UAT_BACKEND_H */
