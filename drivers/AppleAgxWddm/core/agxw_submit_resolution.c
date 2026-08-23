/* SPDX-License-Identifier: MIT */
#include "agxw_submit_resolution.h"

#include <string.h>

_Static_assert(
    (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY &
     (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u)) == 0u,
    "submit-resolution capacity must be a power of two");

static uint32_t agxw_submit_resolution_hash(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31;
    return (uint32_t)value;
}

static int agxw_submit_resolution_epoch_validate(
    const struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation)
{
    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        vm_identity == 0u || mapping_generation == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (cache->vm_identity != vm_identity ||
        cache->mapping_generation != mapping_generation)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

void agxw_submit_resolution_storage_reset(
    struct agxw_submit_resolution_storage *storage)
{
    if (storage != NULL)
        memset(storage, 0, sizeof(*storage));
}

int agxw_submit_resolution_cache_begin(
    struct agxw_submit_resolution_cache *cache,
    struct agxw_submit_resolution_storage *storage,
    uint64_t stamp, uintptr_t vm_identity, uint64_t mapping_generation)
{
    if (cache == NULL || storage == NULL || stamp == 0u ||
        vm_identity == 0u || mapping_generation == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    cache->storage = storage;
    cache->stamp = stamp;
    cache->vm_identity = vm_identity;
    cache->mapping_generation = mapping_generation;
    cache->owner_count = 0u;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

void agxw_submit_resolution_cache_end(
    struct agxw_submit_resolution_cache *cache)
{
    if (cache != NULL)
        memset(cache, 0, sizeof(*cache));
}

int agxw_submit_resolution_owner_lookup(
    const struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation, uint64_t physical,
    struct agxw_submit_owner_resolution *owner)
{
    uint32_t slot;
    uint32_t probe;
    int result = agxw_submit_resolution_epoch_validate(
        cache, vm_identity, mapping_generation);

    if (owner != NULL)
        memset(owner, 0, sizeof(*owner));
    if (result < 0 || owner == NULL || physical == 0u)
        return result < 0 ? result : AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (cache->owner_count >= AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    slot = agxw_submit_resolution_hash(physical) &
           (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);
    for (probe = 0u; probe < AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY; probe++) {
        const struct agxw_submit_owner_entry *entry =
            &cache->storage->owners[slot];

        if (entry->stamp != cache->stamp)
            return AGXW_SUBMIT_RESOLUTION_MISS;
        if (entry->value.physical == physical) {
            *owner = entry->value;
            return AGXW_SUBMIT_RESOLUTION_HIT;
        }
        slot = (slot + 1u) &
               (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);
    }
    return AGXW_SUBMIT_RESOLUTION_MISS;
}

int agxw_submit_resolution_owner_publish(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_owner_resolution *owner)
{
    uint32_t slot;
    uint32_t probe;

    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        owner == NULL || owner->physical == 0u ||
        (owner->kind != AGXW_SUBMIT_OWNER_DIRECT &&
         owner->kind != AGXW_SUBMIT_OWNER_SHADOW) ||
         (owner->kind == AGXW_SUBMIT_OWNER_DIRECT &&
         (owner->allocation_identity != 0u || owner->record_identity != 0u ||
          owner->page_index != 0u || owner->generation != 0u)) ||
        (owner->kind == AGXW_SUBMIT_OWNER_SHADOW &&
         (owner->allocation_identity == 0u || owner->record_identity == 0u ||
          owner->generation == 0u)))
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (cache->owner_count >= AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY)
        return AGXW_SUBMIT_RESOLUTION_ERR_FULL;
    slot = agxw_submit_resolution_hash(owner->physical) &
           (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);
    for (probe = 0u; probe < AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY; probe++) {
        struct agxw_submit_owner_entry *entry =
            &cache->storage->owners[slot];

        if (entry->stamp != cache->stamp ||
            entry->value.physical == owner->physical) {
            if (entry->stamp != cache->stamp)
                cache->owner_count++;
            entry->value = *owner;
            entry->stamp = cache->stamp;
            return AGXW_SUBMIT_RESOLUTION_HIT;
        }
        slot = (slot + 1u) &
               (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);
    }
    return AGXW_SUBMIT_RESOLUTION_ERR_FULL;
}
