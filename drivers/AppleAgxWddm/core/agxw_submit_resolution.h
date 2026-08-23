/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SUBMIT_RESOLUTION_H
#define AGXW_SUBMIT_RESOLUTION_H

#include <stdint.h>

#include "agx_uat.h"
#include "agxw_direct_binding.h"

#define AGXW_SUBMIT_RESOLUTION_PAGE_SHIFT 14u
#define AGXW_SUBMIT_RESOLUTION_PAGE_SIZE \
    (UINT64_C(1) << AGXW_SUBMIT_RESOLUTION_PAGE_SHIFT)
#define AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY 8192u
#define AGXW_SUBMIT_RESOLUTION_PROBE_LIMIT 16u
#define AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT \
    (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY * 7u / 10u)

enum agxw_submit_resolution_result {
    AGXW_SUBMIT_RESOLUTION_MISS = 0,
    AGXW_SUBMIT_RESOLUTION_HIT = 1,
    AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT = -1,
    AGXW_SUBMIT_RESOLUTION_ERR_STALE = -2,
    AGXW_SUBMIT_RESOLUTION_ERR_FULL = -3,
};

struct agxw_submit_va_resolution {
    uint64_t gpu_va;
    uint64_t physical;
    uint64_t leaf;
    int32_t walk_status;
    uint8_t direct_cache_class;
    uint8_t direct_cache_class_valid;
    uint8_t reserved[2];
};

struct agxw_submit_va_entry {
    uint64_t stamp;
    struct agxw_submit_va_resolution value;
};

struct agxw_submit_resolution_token {
    uint64_t stamp;
    uint64_t gpu_va;
    uint32_t slot;
    uint8_t valid;
    uint8_t insertion_reserved;
    uint8_t reserved[2];
};

struct agxw_submit_resolution_storage {
    struct agxw_submit_va_entry
        va[AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY];
};

struct agxw_submit_resolution_cache {
    struct agxw_submit_resolution_storage *storage;
    uint64_t stamp;
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uint64_t ttbat_physical;
    uint32_t vm_id;
    uint32_t count;
    uint32_t reserved;
    uint64_t translation_hits;
    uint64_t translation_misses;
    uint64_t translation_bypasses;
    uint64_t translation_publishes;
    uint64_t translation_lookup_probes;
    uint64_t translation_publish_probes;
    uint64_t translation_max_probe;
    uint64_t lookup_probe_exhaustions;
    uint64_t publish_probe_exhaustions;
    uint64_t load_cap_rejects;
    uint64_t cached_unmapped_hits;
    uint64_t exact_walks;
    uint64_t direct_class_hits;
    uint64_t direct_class_misses;
    uint64_t direct_class_bypasses;
    uint64_t direct_class_publishes;
    uint64_t direct_class_slot_validations;
    uint64_t exact_classifies;
    uint64_t occupancy_high_water;
};

void agxw_submit_resolution_storage_reset(
    struct agxw_submit_resolution_storage *storage);

int agxw_submit_resolution_cache_begin(
    struct agxw_submit_resolution_cache *cache,
    struct agxw_submit_resolution_storage *storage,
    uint64_t stamp, uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id);

void agxw_submit_resolution_cache_end(
    struct agxw_submit_resolution_cache *cache);

int agxw_submit_resolution_lookup(
    struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id, uint64_t gpu_va,
    struct agxw_submit_va_resolution *resolution,
    struct agxw_submit_resolution_token *token);

int agxw_submit_resolution_publish(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    struct agxw_submit_resolution_token *token);

int agxw_submit_resolution_publish_direct_class(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    enum agxw_direct_cache_class cache_class);

int agxw_submit_resolution_lookup_direct_class(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    enum agxw_direct_cache_class *cache_class);

#endif
