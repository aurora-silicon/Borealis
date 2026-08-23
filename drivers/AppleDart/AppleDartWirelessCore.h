/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_WIRELESS_CORE_H
#define NTASI_APPLE_DART_WIRELESS_CORE_H

#include "AppleDartRuntimeCore.h"

#include <stddef.h>
#include <stdint.h>

#define NTASI_DART_WIRELESS_WIFI_RID 0x100u
#define NTASI_DART_WIRELESS_BLUETOOTH_RID 0x101u
#define NTASI_DART_WIRELESS_SID 1u

#define NTASI_DART_WIRELESS_IOVA_BASE 0x20000000ull
#define NTASI_DART_WIRELESS_IOVA_LIMIT 0xfffffe00ull
#define NTASI_DART_WIRELESS_WIFI_BASE 0x20000000ull
#define NTASI_DART_WIRELESS_WIFI_LENGTH 0x01800000ull
#define NTASI_DART_WIRELESS_BLUETOOTH_BASE 0x21800000ull
#define NTASI_DART_WIRELESS_BLUETOOTH_LENGTH 0x00800000ull
#define NTASI_DART_WIRELESS_GUARD_LENGTH ((uint64_t)NTASI_DART_PAGE_SIZE)

#define NTASI_DART_WIRELESS_PAGE_BITMAP_BYTES NTASI_DART_USED_BYTES
#define NTASI_DART_WIRELESS_MAX_RECORDS \
    (NTASI_DART_TABLE_ENTRIES - 4u)

enum ntasi_dart_wireless_status {
    NTASI_DART_WIRELESS_OK = 0,
    NTASI_DART_WIRELESS_ERR_ARGUMENT = -40,
    NTASI_DART_WIRELESS_ERR_ALIGN = -41,
    NTASI_DART_WIRELESS_ERR_UNSUPPORTED = -42,
    NTASI_DART_WIRELESS_ERR_DUPLICATE = -43,
    NTASI_DART_WIRELESS_ERR_STALE_TOKEN = -44,
    NTASI_DART_WIRELESS_ERR_BUSY = -45,
    NTASI_DART_WIRELESS_ERR_QUOTA = -46,
    NTASI_DART_WIRELESS_ERR_CAPACITY = -47,
    NTASI_DART_WIRELESS_ERR_STALE_HANDLE = -48,
    NTASI_DART_WIRELESS_ERR_OWNER = -49,
    NTASI_DART_WIRELESS_ERR_STATE = -50,
    NTASI_DART_WIRELESS_ERR_TRANSITION = -51,
};

enum ntasi_dart_wireless_allocation_state {
    NTASI_DART_WIRELESS_ALLOCATION_RESERVED = 1,
    NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED = 2,
    NTASI_DART_WIRELESS_ALLOCATION_AWAIT_INVALIDATION = 3,
};

/* Values are deliberately opaque. Callers must not decode or synthesize them. */
struct ntasi_dart_wireless_client_token {
    uint64_t opaque;
};

struct ntasi_dart_wireless_allocation_handle {
    uint64_t opaque;
};

struct ntasi_dart_wireless_reservation {
    struct ntasi_dart_wireless_allocation_handle handle;
    uint64_t iova;
    uint64_t length;
};

struct ntasi_dart_wireless_allocation_info {
    uint32_t rid;
    uint32_t sid;
    uint64_t iova;
    uint64_t length;
    enum ntasi_dart_wireless_allocation_state state;
};

struct ntasi_dart_wireless_client_stats {
    uint32_t rid;
    uint32_t sid;
    uint64_t partition_base;
    uint64_t partition_length;
    uint64_t usable_base;
    uint64_t usable_length;
    uint64_t guard_bytes;
    uint64_t reserved_bytes;
    uint64_t published_bytes;
    uint64_t awaiting_invalidation_bytes;
    uint64_t free_bytes;
    size_t live_allocations;
};

/*
 * Caller-owned bookkeeping. These fields are public only so callers can
 * provide static storage; callers must not inspect or mutate them after init.
 */
struct ntasi_dart_wireless_allocation_storage {
    uint64_t iova;
    uint64_t length;
    uint64_t generation;
    uint32_t owner;
    uint32_t state;
};

struct ntasi_dart_wireless_client_storage {
    uint64_t generation;
    int acquired;
};

struct ntasi_dart_wireless_core {
    struct ntasi_dart_wireless_allocation_storage *allocations;
    uint8_t *page_bitmap;
    size_t allocation_capacity;
    struct ntasi_dart_wireless_client_storage clients[2];
    uint32_t magic;
};

/*
 * Synchronization contract
 * ------------------------
 * The core contains no lock and no global state. The caller must hold the same
 * exclusive external lock across every API call for a given core, including
 * init and read-only query/stat calls. The lock must also cover the caller's
 * page-table publication, device quiesce/unmap, and invalidation operation
 * before reporting those operations as completed to this core.
 *
 * `page_bitmap` points to NTASI_DART_WIRELESS_PAGE_BITMAP_BYTES bytes.
 * `allocations` contains `allocation_capacity` records, between 1 and
 * NTASI_DART_WIRELESS_MAX_RECORDS. No dynamic allocation is performed.
 */
int ntasi_dart_wireless_init(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_allocation_storage *allocations,
    size_t allocation_capacity,
    uint8_t *page_bitmap);

int ntasi_dart_wireless_acquire_client(
    struct ntasi_dart_wireless_core *core, uint32_t rid, uint32_t sid,
    struct ntasi_dart_wireless_client_token *token);

int ntasi_dart_wireless_release_client(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token);

int ntasi_dart_wireless_reserve(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token, uint64_t length,
    struct ntasi_dart_wireless_reservation *reservation);

/*
 * `publication_completed` must be exactly 0 or 1. A zero result reports a
 * failed publication and leaves the allocation RESERVED (fail closed).
 */
int ntasi_dart_wireless_publish_mapping(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    int publication_completed);

/*
 * The caller reports success only after the client is quiesced and its PTEs
 * are no longer published. Failure leaves the allocation PUBLISHED.
 */
int ntasi_dart_wireless_begin_unmap(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    int unmap_completed);

/*
 * Failure leaves the IOVA reserved in AWAIT_INVALIDATION. Only a successful
 * completion makes the IOVA reusable and invalidates the handle.
 */
int ntasi_dart_wireless_complete_invalidation(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    int invalidation_completed);

/*
 * Releases a RESERVED allocation only when the caller guarantees no mapping
 * was published (including after it has cleaned up a failed publication).
 */
int ntasi_dart_wireless_rollback_before_publish(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle);

int ntasi_dart_wireless_query_allocation(
    const struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    struct ntasi_dart_wireless_allocation_info *info);

int ntasi_dart_wireless_get_client_stats(
    const struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_client_stats *stats);

#endif
