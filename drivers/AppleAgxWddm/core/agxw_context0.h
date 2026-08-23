/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_CONTEXT0_H
#define AGXW_CONTEXT0_H

/*
 * Transactional context-0 UAT publication.
 *
 * Firmware owns the handoff lock while the host owns allocation and the
 * TTBAT slot.  Keeping this sequence in a platform-neutral core makes the
 * dangerous failure case explicit: if slot-zero cannot be unpublished, its
 * 16-KiB root must remain allocated and every lower hardware prerequisite
 * must remain alive.
 */

#include <stdint.h>

#include "agx_uat.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_context0_status {
    AGXW_CONTEXT0_OK = 0,
    AGXW_CONTEXT0_ERR_ARGUMENT = -1,
    AGXW_CONTEXT0_ERR_PLATFORM_UNAVAILABLE = -2,
    AGXW_CONTEXT0_ERR_STATE = -3,
    AGXW_CONTEXT0_ERR_ROOT = -4,
    AGXW_CONTEXT0_ERR_PLATFORM = -5,
    AGXW_CONTEXT0_ERR_ROLLBACK = -6,
    AGXW_CONTEXT0_ERR_STOP = -7
};

struct agxw_context0_page {
    uint64_t physical_address;
    uint64_t cpu_cookie;
    uint64_t platform_cookie;
};

typedef int32_t (*agxw_context0_prepare_handoff_fn)(void *context);
typedef int32_t (*agxw_context0_allocate_root_fn)(
    void *context, struct agxw_context0_page *out_page);
typedef void (*agxw_context0_free_root_fn)(
    void *context, const struct agxw_context0_page *page);
typedef int32_t (*agxw_context0_publish_fn)(
    void *context, uint64_t ttbr0, uint64_t ttbr1);
typedef int32_t (*agxw_context0_unpublish_fn)(void *context);
typedef void (*agxw_context0_tlbi_fn)(void *context);
typedef int32_t (*agxw_context0_configure_users_fn)(
    void *context, uint64_t kernel_ttbr1_physical);
typedef int32_t (*agxw_context0_unconfigure_users_fn)(void *context);

struct agxw_context0_ops {
    void *context;
    agxw_context0_prepare_handoff_fn prepare_handoff;
    agxw_context0_allocate_root_fn allocate_root;
    agxw_context0_free_root_fn free_root;
    agxw_context0_publish_fn publish;
    agxw_context0_unpublish_fn unpublish;
    agxw_context0_tlbi_fn tlbi;
    agxw_context0_configure_users_fn configure_users;
    agxw_context0_unconfigure_users_fn unconfigure_users;
};

struct agxw_context0_state {
    struct agxw_context0_page root;
    uint64_t ttbr0;
    uint64_t ttbr1;
    int32_t platform_status;
    int32_t start_platform_status;
    uint8_t root_allocated;
    uint8_t published;
    uint8_t users_configured;
    uint8_t started;
    uint8_t transition_active;
};

void agxw_context0_state_init(struct agxw_context0_state *state);

int agxw_context0_start(struct agxw_context0_state *state,
                        const struct agxw_context0_ops *ops,
                        uint64_t kernel_ttbr1_physical);

/* Stop is retryable. A failed unconfigure/unpublish retains every object that
 * may still be visible to firmware; a later call resumes at that boundary. */
int agxw_context0_stop(struct agxw_context0_state *state,
                       const struct agxw_context0_ops *ops);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_CONTEXT0_H */
