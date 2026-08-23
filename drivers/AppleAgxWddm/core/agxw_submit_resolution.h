/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SUBMIT_RESOLUTION_H
#define AGXW_SUBMIT_RESOLUTION_H

#include <stddef.h>
#include <stdint.h>

/*
 * The Steam/cursor capture averaged about 2,400 native-page visits per submit.
 * A 4,096-slot open-addressed owner table keeps that working set below a 60%
 * load factor without allocation in the DDI. Exhaustion is an optimization
 * miss: callers retain the exact registry path for every later page.
 */
#define AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY 4096u

enum agxw_submit_resolution_result {
    AGXW_SUBMIT_RESOLUTION_MISS = 0,
    AGXW_SUBMIT_RESOLUTION_HIT = 1,
    AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT = -1,
    AGXW_SUBMIT_RESOLUTION_ERR_STALE = -2,
    AGXW_SUBMIT_RESOLUTION_ERR_FULL = -3,
};

enum agxw_submit_owner_kind {
    AGXW_SUBMIT_OWNER_UNKNOWN = 0,
    AGXW_SUBMIT_OWNER_DIRECT = 1,
    AGXW_SUBMIT_OWNER_SHADOW = 2,
};

struct agxw_submit_owner_resolution {
    uint64_t physical;
    uintptr_t allocation_identity;
    uintptr_t record_identity;
    size_t page_index;
    uint64_t generation;
    uint8_t kind;
};

struct agxw_submit_owner_entry {
    uint64_t stamp;
    struct agxw_submit_owner_resolution value;
};

struct agxw_submit_resolution_storage {
    struct agxw_submit_owner_entry
        owners[AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY];
};

struct agxw_submit_resolution_cache {
    struct agxw_submit_resolution_storage *storage;
    uint64_t stamp;
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uint32_t owner_count;
};

void agxw_submit_resolution_storage_reset(
    struct agxw_submit_resolution_storage *storage);

int agxw_submit_resolution_cache_begin(
    struct agxw_submit_resolution_cache *cache,
    struct agxw_submit_resolution_storage *storage,
    uint64_t stamp, uintptr_t vm_identity, uint64_t mapping_generation);

void agxw_submit_resolution_cache_end(
    struct agxw_submit_resolution_cache *cache);

int agxw_submit_resolution_owner_lookup(
    const struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation, uint64_t physical,
    struct agxw_submit_owner_resolution *owner);

int agxw_submit_resolution_owner_publish(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_owner_resolution *owner);

#endif
