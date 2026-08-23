/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_sync_wait.h"

#include <string.h>

void
ntasi_agx_sync_wait_registry_init(
    struct ntasi_agx_sync_wait_registry *registry)
{
    if (registry == NULL)
        return;
    memset(registry, 0, sizeof(*registry));
    registry->next_token = 1;
}

int
ntasi_agx_sync_wait_register(
    struct ntasi_agx_sync_wait_registry *registry, uint32_t waiter_id,
    uintptr_t request_cookie, enum ntasi_agx_sync_wait_kind kind,
    bool wait_all, uint64_t deadline_nsec, uint64_t *out_token)
{
    uint32_t free_index = NTASI_AGX_SYNC_WAIT_MAX;

    if (registry == NULL || out_token == NULL || waiter_id == 0 ||
        request_cookie == (uintptr_t)0 ||
        (kind != NTASI_AGX_SYNC_WAIT_BINARY &&
         kind != NTASI_AGX_SYNC_WAIT_TIMELINE) ||
        registry->next_token == 0)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++) {
        const struct ntasi_agx_sync_wait_record *record =
            &registry->records[i];

        if (!record->in_use) {
            if (free_index == NTASI_AGX_SYNC_WAIT_MAX)
                free_index = i;
            continue;
        }
        if (record->waiter_id == waiter_id ||
            record->request_cookie == request_cookie)
            return NTASI_AGX_SYNC_WAIT_ERR_BUSY;
    }
    if (free_index == NTASI_AGX_SYNC_WAIT_MAX)
        return NTASI_AGX_SYNC_WAIT_ERR_NO_SPACE;

    registry->records[free_index].in_use = true;
    registry->records[free_index].wait_all = wait_all;
    registry->records[free_index].kind = kind;
    registry->records[free_index].waiter_id = waiter_id;
    registry->records[free_index].token = registry->next_token++;
    registry->records[free_index].deadline_nsec = deadline_nsec;
    registry->records[free_index].request_cookie = request_cookie;
    *out_token = registry->records[free_index].token;
    return NTASI_AGX_SYNC_WAIT_OK;
}

int
ntasi_agx_sync_wait_peek(
    const struct ntasi_agx_sync_wait_registry *registry, uint32_t index,
    struct ntasi_agx_sync_wait_record *out_record)
{
    if (registry == NULL || out_record == NULL ||
        index >= NTASI_AGX_SYNC_WAIT_MAX)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    if (!registry->records[index].in_use)
        return NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND;
    *out_record = registry->records[index];
    return NTASI_AGX_SYNC_WAIT_OK;
}

static int
take_exact(struct ntasi_agx_sync_wait_registry *registry, uint32_t index,
           uint32_t waiter_id, uint64_t token, uintptr_t request_cookie,
           struct ntasi_agx_sync_wait_record *out_record)
{
    struct ntasi_agx_sync_wait_record *record;

    if (registry == NULL || out_record == NULL ||
        index >= NTASI_AGX_SYNC_WAIT_MAX || waiter_id == 0 || token == 0 ||
        request_cookie == (uintptr_t)0)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    record = &registry->records[index];
    if (!record->in_use || record->waiter_id != waiter_id ||
        record->token != token || record->request_cookie != request_cookie)
        return NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND;
    *out_record = *record;
    memset(record, 0, sizeof(*record));
    return NTASI_AGX_SYNC_WAIT_OK;
}

int
ntasi_agx_sync_wait_take_waiter(
    struct ntasi_agx_sync_wait_registry *registry, uint32_t waiter_id,
    uint64_t token, uintptr_t request_cookie,
    struct ntasi_agx_sync_wait_record *out_record)
{
    if (registry == NULL)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++)
        if (registry->records[i].in_use &&
            registry->records[i].waiter_id == waiter_id)
            return take_exact(registry, i, waiter_id, token,
                              request_cookie, out_record);
    return NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND;
}

int
ntasi_agx_sync_wait_take_request(
    struct ntasi_agx_sync_wait_registry *registry, uintptr_t request_cookie,
    uint64_t token, struct ntasi_agx_sync_wait_record *out_record)
{
    if (registry == NULL)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++)
        if (registry->records[i].in_use &&
            registry->records[i].request_cookie == request_cookie)
            return take_exact(registry, i, registry->records[i].waiter_id,
                              token, request_cookie, out_record);
    return NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND;
}

uint32_t
ntasi_agx_sync_wait_count(
    const struct ntasi_agx_sync_wait_registry *registry)
{
    uint32_t count = 0;

    if (registry == NULL)
        return 0;
    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++)
        if (registry->records[i].in_use)
            count++;
    return count;
}

int
ntasi_agx_sync_wait_qpc_to_ns(
    uint64_t counter, uint64_t frequency, uint64_t *out_nanoseconds)
{
    const uint64_t billion = UINT64_C(1000000000);
    uint64_t seconds, remainder, whole, fraction;

    if (frequency == 0 || out_nanoseconds == NULL)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    seconds = counter / frequency;
    remainder = counter % frequency;
    if (seconds > UINT64_MAX / billion ||
        remainder > UINT64_MAX / billion)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    whole = seconds * billion;
    fraction = (remainder * billion) / frequency;
    if (whole > UINT64_MAX - fraction)
        return NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT;
    *out_nanoseconds = whole + fraction;
    return NTASI_AGX_SYNC_WAIT_OK;
}
