/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SYNC_WAIT_H
#define NTASI_AGX_SYNC_WAIT_H

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_SYNC_WAIT_MAX 32u

enum ntasi_agx_sync_wait_status {
    NTASI_AGX_SYNC_WAIT_OK = 0,
    NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT = -1,
    NTASI_AGX_SYNC_WAIT_ERR_NO_SPACE = -2,
    NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND = -3,
    NTASI_AGX_SYNC_WAIT_ERR_BUSY = -4,
};

enum ntasi_agx_sync_wait_kind {
    NTASI_AGX_SYNC_WAIT_BINARY = 1,
    NTASI_AGX_SYNC_WAIT_TIMELINE = 2,
};

struct ntasi_agx_sync_wait_record {
    bool in_use;
    bool wait_all;
    enum ntasi_agx_sync_wait_kind kind;
    uint32_t waiter_id;
    uint64_t token;
    uint64_t deadline_nsec;
    uintptr_t request_cookie;
};

struct ntasi_agx_sync_wait_registry {
    struct ntasi_agx_sync_wait_record records[NTASI_AGX_SYNC_WAIT_MAX];
    uint64_t next_token;
};

void ntasi_agx_sync_wait_registry_init(
    struct ntasi_agx_sync_wait_registry *registry);

int ntasi_agx_sync_wait_register(
    struct ntasi_agx_sync_wait_registry *registry, uint32_t waiter_id,
    uintptr_t request_cookie, enum ntasi_agx_sync_wait_kind kind,
    bool wait_all, uint64_t deadline_nsec, uint64_t *out_token);

int ntasi_agx_sync_wait_peek(
    const struct ntasi_agx_sync_wait_registry *registry, uint32_t index,
    struct ntasi_agx_sync_wait_record *out_record);

int ntasi_agx_sync_wait_take_waiter(
    struct ntasi_agx_sync_wait_registry *registry, uint32_t waiter_id,
    uint64_t token, uintptr_t request_cookie,
    struct ntasi_agx_sync_wait_record *out_record);

int ntasi_agx_sync_wait_take_request(
    struct ntasi_agx_sync_wait_registry *registry, uintptr_t request_cookie,
    uint64_t token, struct ntasi_agx_sync_wait_record *out_record);

uint32_t ntasi_agx_sync_wait_count(
    const struct ntasi_agx_sync_wait_registry *registry);

int ntasi_agx_sync_wait_qpc_to_ns(
    uint64_t counter, uint64_t frequency, uint64_t *out_nanoseconds);

#endif
