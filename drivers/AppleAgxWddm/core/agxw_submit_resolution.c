/* SPDX-License-Identifier: MIT */
#include "agxw_submit_resolution.h"

#include <string.h>

_Static_assert(
    (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY &
     (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u)) == 0u,
    "submit-resolution capacity must be a power of two");
_Static_assert(
    AGXW_SUBMIT_RESOLUTION_PROBE_LIMIT <=
        AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY,
    "submit-resolution probe budget must fit storage");

int agxw_submit_publication_authority_matches(
    const struct agxw_submit_publication_authority *captured,
    const struct agxw_submit_publication_authority *current)
{
    if (captured == NULL || current == NULL ||
        captured->vm_identity == 0u || current->vm_identity == 0u ||
        captured->mapping_generation == 0u ||
        current->mapping_generation == 0u ||
        captured->direct_binding_generation == 0u ||
        current->direct_binding_generation == 0u ||
        captured->pfn_conflict_generation == 0u ||
        current->pfn_conflict_generation == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    return captured->vm_identity == current->vm_identity &&
                   captured->mapping_generation ==
                       current->mapping_generation &&
                   captured->direct_binding_generation ==
                       current->direct_binding_generation &&
                   captured->pfn_conflict_generation ==
                       current->pfn_conflict_generation &&
                   captured->shadow_lookup_generation ==
                       current->shadow_lookup_generation
               ? AGXW_SUBMIT_RESOLUTION_HIT
               : AGXW_SUBMIT_RESOLUTION_MISS;
}

int agxw_submit_publication_authority_advance_disjoint(
    struct agxw_submit_publication_authority *captured,
    uint64_t old_mapping_generation,
    uint64_t new_mapping_generation,
    uint64_t current_direct_binding_generation,
    uint64_t current_pfn_conflict_generation,
    uint64_t current_shadow_lookup_generation)
{
    if (captured == NULL || captured->vm_identity == 0u ||
        old_mapping_generation == 0u || new_mapping_generation == 0u ||
        old_mapping_generation == new_mapping_generation ||
        current_direct_binding_generation == 0u ||
        current_pfn_conflict_generation == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (captured->mapping_generation != old_mapping_generation ||
        captured->direct_binding_generation == 0u ||
        captured->pfn_conflict_generation !=
            current_pfn_conflict_generation ||
        captured->shadow_lookup_generation !=
            current_shadow_lookup_generation)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    captured->mapping_generation = new_mapping_generation;
    captured->direct_binding_generation =
        current_direct_binding_generation;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

int agxw_submit_publication_plan_init(
    struct agxw_submit_publication_plan *plan,
    struct agxw_submit_publication_page *pages,
    uint32_t capacity)
{
    if (plan == NULL || pages == NULL || capacity == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    memset(plan, 0, sizeof(*plan));
    plan->pages = pages;
    plan->capacity = capacity;
    plan->valid = 1u;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

int agxw_submit_publication_plan_append(
    struct agxw_submit_publication_plan *plan,
    uint64_t gpu_va, uint64_t physical,
    enum agxw_direct_cache_class cache_class)
{
    struct agxw_submit_publication_page *page;

    if (plan == NULL || plan->pages == NULL || plan->capacity == 0u ||
        plan->valid == 0u || plan->sealed != 0u || gpu_va == 0u ||
        physical == 0u ||
        (gpu_va & (AGXW_SUBMIT_RESOLUTION_PAGE_SIZE - 1u)) != 0u ||
        (physical & (AGXW_SUBMIT_RESOLUTION_PAGE_SIZE - 1u)) != 0u ||
        (cache_class != AGXW_DIRECT_CACHE_WRITEBACK &&
         cache_class != AGXW_DIRECT_CACHE_WRITECOMBINED))
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (plan->count != 0u) {
        page = &plan->pages[plan->count - 1u];
        if (gpu_va < page->gpu_va) {
            plan->valid = 0u;
            return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
        }
        if (gpu_va == page->gpu_va) {
            if (physical != page->physical ||
                cache_class !=
                    (enum agxw_direct_cache_class)page->cache_class) {
                plan->valid = 0u;
                return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
            }
            return AGXW_SUBMIT_RESOLUTION_HIT;
        }
    }
    if (plan->count == plan->capacity) {
        plan->valid = 0u;
        return AGXW_SUBMIT_RESOLUTION_ERR_FULL;
    }
    page = &plan->pages[plan->count++];
    page->gpu_va = gpu_va;
    page->physical = physical;
    page->cache_class = (uint8_t)cache_class;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

int agxw_submit_publication_plan_seal(
    struct agxw_submit_publication_plan *plan)
{
    if (plan == NULL || plan->pages == NULL || plan->capacity == 0u ||
        plan->valid == 0u || plan->sealed != 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    plan->sealed = 1u;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

int agxw_submit_publication_plan_lookup_span(
    const struct agxw_submit_publication_plan *plan,
    uint64_t gpu_va, uint64_t length,
    uint32_t *first_page, uint32_t *page_count)
{
    const uint64_t page_mask = AGXW_SUBMIT_RESOLUTION_PAGE_SIZE - 1u;
    uint64_t first;
    uint64_t end;
    uint64_t count64;
    uint32_t low;
    uint32_t high;

    if (first_page != NULL)
        *first_page = 0u;
    if (page_count != NULL)
        *page_count = 0u;
    if (plan == NULL || plan->pages == NULL || plan->capacity == 0u ||
        plan->valid == 0u || plan->sealed == 0u || gpu_va == 0u ||
        length == 0u || gpu_va > UINT64_MAX - length ||
        first_page == NULL || page_count == NULL)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    first = gpu_va & ~page_mask;
    end = gpu_va + length;
    count64 = ((end - 1u) & ~page_mask) /
                  AGXW_SUBMIT_RESOLUTION_PAGE_SIZE -
              first / AGXW_SUBMIT_RESOLUTION_PAGE_SIZE + 1u;
    if (count64 == 0u || count64 > UINT32_MAX)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    low = 0u;
    high = plan->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2u;

        if (plan->pages[middle].gpu_va < first)
            low = middle + 1u;
        else
            high = middle;
    }
    if (low >= plan->count || plan->pages[low].gpu_va != first ||
        count64 > (uint64_t)(plan->count - low))
        return AGXW_SUBMIT_RESOLUTION_MISS;
    /* Append already proved every immutable entry aligned and strictly
     * increasing. With count64 entries between these exact endpoints, no
     * interior VA can skip a native page. Coverage is therefore constant-time
     * after the lower_bound; publication itself is the only linear pass. */
    if (plan->pages[low + (uint32_t)count64 - 1u].gpu_va !=
        first + (count64 - 1u) * AGXW_SUBMIT_RESOLUTION_PAGE_SIZE)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    *first_page = low;
    *page_count = (uint32_t)count64;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

static uint64_t agxw_submit_resolution_hash(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31;
    return value;
}

static uint32_t agxw_submit_resolution_slot(uint64_t hash)
{
    return (uint32_t)hash &
           (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);
}

static uint32_t agxw_submit_resolution_step(uint64_t gpu_va)
{
    uint64_t hash = agxw_submit_resolution_hash(
        gpu_va ^ UINT64_C(0xd1b54a32d192ed03));
    uint32_t step = ((uint32_t)(hash >> 32) | 1u) &
        (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);

    return step != 0u ? step : 1u;
}

static int agxw_submit_resolution_epoch_validate(
    const struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id)
{
    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        vm_identity == 0u || mapping_generation == 0u ||
        ttbat_physical == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (cache->vm_identity != vm_identity ||
        cache->mapping_generation != mapping_generation ||
        cache->ttbat_physical != ttbat_physical ||
        cache->vm_id != vm_id)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

static int agxw_submit_resolution_value_validate(
    const struct agxw_submit_va_resolution *resolution)
{
    if (resolution == NULL ||
        (resolution->gpu_va &
         (AGXW_SUBMIT_RESOLUTION_PAGE_SIZE - 1u)) != 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (resolution->walk_status == NTASI_AGX_UAT_OK) {
        if (resolution->physical == 0u ||
            (resolution->physical &
             (AGXW_SUBMIT_RESOLUTION_PAGE_SIZE - 1u)) != 0u ||
            resolution->leaf == 0u)
            return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    } else if (resolution->walk_status == NTASI_AGX_UAT_ERR_UNMAPPED) {
        if (resolution->physical != 0u || resolution->leaf != 0u ||
            resolution->direct_cache_class_valid != 0u)
            return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    } else {
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    }
    if (resolution->direct_cache_class_valid != 0u ||
        resolution->direct_cache_class != AGXW_DIRECT_CACHE_UNKNOWN)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

static void agxw_submit_resolution_token_reset(
    struct agxw_submit_resolution_token *token)
{
    if (token != NULL)
        memset(token, 0, sizeof(*token));
}

static void agxw_submit_resolution_token_set_hit(
    struct agxw_submit_resolution_token *token,
    const struct agxw_submit_resolution_cache *cache,
    uint64_t gpu_va, uint32_t slot)
{
    if (token == NULL)
        return;
    memset(token, 0, sizeof(*token));
    token->stamp = cache->stamp;
    token->gpu_va = gpu_va;
    token->slot = slot;
    token->valid = 1u;
}

static void agxw_submit_resolution_token_set_reservation(
    struct agxw_submit_resolution_token *token,
    const struct agxw_submit_resolution_cache *cache,
    uint64_t gpu_va, uint32_t slot)
{
    if (token == NULL)
        return;
    memset(token, 0, sizeof(*token));
    token->stamp = cache->stamp;
    token->gpu_va = gpu_va;
    token->slot = slot;
    token->valid = 1u;
    token->insertion_reserved = 1u;
}

static struct agxw_submit_va_entry *agxw_submit_resolution_token_entry(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token)
{
    struct agxw_submit_va_entry *entry;

    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        resolution == NULL || token == NULL || token->valid == 0u ||
        token->insertion_reserved != 0u || token->stamp != cache->stamp ||
        token->gpu_va != resolution->gpu_va ||
        token->slot >= AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY)
        return NULL;
    entry = &cache->storage->va[token->slot];
    if (entry->stamp != cache->stamp ||
        entry->value.gpu_va != resolution->gpu_va ||
        entry->value.physical != resolution->physical ||
        entry->value.leaf != resolution->leaf ||
        entry->value.walk_status != resolution->walk_status)
        return NULL;
    return entry;
}

static void agxw_submit_resolution_note_lookup_probe(
    struct agxw_submit_resolution_cache *cache, uint32_t probes)
{
    cache->translation_lookup_probes += probes;
    if (cache->translation_max_probe < probes)
        cache->translation_max_probe = probes;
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
    struct agxw_submit_owner_storage *owner_storage,
    uint64_t stamp, uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id)
{
    if (cache == NULL || storage == NULL || stamp == 0u ||
        vm_identity == 0u || mapping_generation == 0u ||
        ttbat_physical == 0u || vm_id == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    memset(cache, 0, sizeof(*cache));
    cache->storage = storage;
    cache->owner_storage = owner_storage;
    cache->stamp = stamp;
    cache->vm_identity = vm_identity;
    cache->mapping_generation = mapping_generation;
    cache->ttbat_physical = ttbat_physical;
    cache->vm_id = vm_id;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

void agxw_submit_resolution_cache_end(
    struct agxw_submit_resolution_cache *cache)
{
    if (cache != NULL)
        memset(cache, 0, sizeof(*cache));
}

int agxw_submit_resolution_lookup(
    struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id, uint64_t gpu_va,
    struct agxw_submit_va_resolution *resolution,
    struct agxw_submit_resolution_token *token)
{
    uint64_t hash;
    uint32_t slot;
    uint32_t step;
    uint32_t probe;
    int result = agxw_submit_resolution_epoch_validate(
        cache, vm_identity, mapping_generation, ttbat_physical, vm_id);

    if (resolution != NULL)
        memset(resolution, 0, sizeof(*resolution));
    agxw_submit_resolution_token_reset(token);
    if (result < 0 || resolution == NULL || token == NULL ||
        (gpu_va & (AGXW_SUBMIT_RESOLUTION_PAGE_SIZE - 1u)) != 0u)
        return result < 0 ? result : AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    hash = agxw_submit_resolution_hash(gpu_va);
    slot = agxw_submit_resolution_slot(hash);
    step = agxw_submit_resolution_step(gpu_va);
    for (probe = 0u; probe < AGXW_SUBMIT_RESOLUTION_PROBE_LIMIT; probe++) {
        const struct agxw_submit_va_entry *entry =
            &cache->storage->va[slot];

        if (entry->stamp != cache->stamp) {
            agxw_submit_resolution_note_lookup_probe(cache, probe + 1u);
            cache->translation_misses++;
            if (cache->count < AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT) {
                agxw_submit_resolution_token_set_reservation(
                    token, cache, gpu_va, slot);
            } else {
                cache->load_cap_rejects++;
            }
            return AGXW_SUBMIT_RESOLUTION_MISS;
        }
        if (entry->value.gpu_va == gpu_va) {
            agxw_submit_resolution_note_lookup_probe(cache, probe + 1u);
            *resolution = entry->value;
            agxw_submit_resolution_token_set_hit(
                token, cache, gpu_va, slot);
            cache->translation_hits++;
            if (entry->value.walk_status == NTASI_AGX_UAT_ERR_UNMAPPED)
                cache->cached_unmapped_hits++;
            return AGXW_SUBMIT_RESOLUTION_HIT;
        }
        slot = (slot + step) &
               (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u);
    }
    agxw_submit_resolution_note_lookup_probe(
        cache, AGXW_SUBMIT_RESOLUTION_PROBE_LIMIT);
    cache->lookup_probe_exhaustions++;
    cache->translation_misses++;
    return AGXW_SUBMIT_RESOLUTION_MISS;
}

int agxw_submit_resolution_publish(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    struct agxw_submit_resolution_token *token)
{
    struct agxw_submit_va_entry *entry;

    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        token == NULL ||
        agxw_submit_resolution_value_validate(resolution) < 0)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (token->valid == 0u)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    if (token->insertion_reserved == 0u ||
        token->stamp != cache->stamp ||
        token->gpu_va != resolution->gpu_va ||
        token->slot >= AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    if (cache->count >= AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT) {
        cache->load_cap_rejects++;
        agxw_submit_resolution_token_reset(token);
        return AGXW_SUBMIT_RESOLUTION_ERR_FULL;
    }
    entry = &cache->storage->va[token->slot];
    if (entry->stamp == cache->stamp)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    entry->value = *resolution;
    if (cache->owner_storage != NULL) {
        memset(&cache->owner_storage->owners[token->slot], 0,
               sizeof(cache->owner_storage->owners[token->slot]));
    }
    entry->stamp = cache->stamp;
    cache->count++;
    cache->translation_publishes++;
    if (cache->occupancy_high_water < cache->count)
        cache->occupancy_high_water = cache->count;
    agxw_submit_resolution_token_set_hit(
        token, cache, resolution->gpu_va, token->slot);
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

int agxw_submit_resolution_lookup_direct_class(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    enum agxw_direct_cache_class *cache_class)
{
    const struct agxw_submit_va_entry *entry;

    if (cache_class != NULL)
        *cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        resolution == NULL || cache_class == NULL ||
        resolution->walk_status != NTASI_AGX_UAT_OK)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    cache->direct_class_slot_validations++;
    entry = agxw_submit_resolution_token_entry(
        cache, resolution, token);
    if (entry == NULL && token != NULL && token->valid != 0u) {
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    }
    if (entry != NULL && entry->value.direct_cache_class_valid != 0u) {
        *cache_class = (enum agxw_direct_cache_class)
            entry->value.direct_cache_class;
        cache->direct_class_hits++;
        return AGXW_SUBMIT_RESOLUTION_HIT;
    }
    cache->direct_class_misses++;
    return AGXW_SUBMIT_RESOLUTION_MISS;
}

int agxw_submit_resolution_publish_direct_class(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    enum agxw_direct_cache_class cache_class)
{
    struct agxw_submit_va_entry *entry;

    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        resolution == NULL ||
        resolution->walk_status != NTASI_AGX_UAT_OK ||
        cache_class < AGXW_DIRECT_CACHE_WRITEBACK ||
        cache_class > AGXW_DIRECT_CACHE_WRITECOMBINED)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    entry = agxw_submit_resolution_token_entry(cache, resolution, token);
    if (entry == NULL && token != NULL && token->valid != 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    if (entry == NULL)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    if (cache->owner_storage != NULL &&
        cache->owner_storage->owners[token->slot].kind ==
        AGXW_SUBMIT_OWNER_SHADOW)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    if (entry->value.direct_cache_class_valid != 0u &&
        entry->value.direct_cache_class != (uint8_t)cache_class)
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    if (entry->value.direct_cache_class_valid == 0u) {
        entry->value.direct_cache_class = (uint8_t)cache_class;
        entry->value.direct_cache_class_valid = 1u;
        cache->direct_class_publishes++;
    }
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

static int agxw_submit_owner_validate(
    const struct agxw_submit_owner_resolution *owner)
{
    if (owner == NULL)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (owner->kind == AGXW_SUBMIT_OWNER_DIRECT) {
        return owner->allocation_identity == 0u &&
                       owner->page_index == 0u
                   ? AGXW_SUBMIT_RESOLUTION_HIT
                   : AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    }
    if (owner->kind == AGXW_SUBMIT_OWNER_SHADOW) {
        return owner->allocation_identity != 0u && owner->generation != 0u
                   ? AGXW_SUBMIT_RESOLUTION_HIT
                   : AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    }
    return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
}

int agxw_submit_resolution_lookup_owner(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    struct agxw_submit_owner_resolution *owner)
{
    const struct agxw_submit_va_entry *entry;
    const struct agxw_submit_owner_resolution *cached_owner;

    if (owner != NULL)
        memset(owner, 0, sizeof(*owner));
    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        resolution == NULL || owner == NULL ||
        resolution->walk_status != NTASI_AGX_UAT_OK)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (cache->owner_storage == NULL) {
        cache->owner_bypasses++;
        return AGXW_SUBMIT_RESOLUTION_MISS;
    }
    if (token == NULL || token->valid == 0u) {
        cache->owner_bypasses++;
        return AGXW_SUBMIT_RESOLUTION_MISS;
    }
    entry = agxw_submit_resolution_token_entry(cache, resolution, token);
    if (entry == NULL) {
        cache->owner_stale++;
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    }
    cached_owner = &cache->owner_storage->owners[token->slot];
    if (cached_owner->kind == AGXW_SUBMIT_OWNER_UNKNOWN) {
        cache->owner_misses++;
        return AGXW_SUBMIT_RESOLUTION_MISS;
    }
    if (agxw_submit_owner_validate(cached_owner) !=
            AGXW_SUBMIT_RESOLUTION_HIT ||
        (cached_owner->kind == AGXW_SUBMIT_OWNER_SHADOW &&
         entry->value.direct_cache_class_valid != 0u)) {
        cache->owner_stale++;
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    }
    *owner = *cached_owner;
    cache->owner_hits++;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}

int agxw_submit_resolution_publish_owner(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    const struct agxw_submit_owner_resolution *owner)
{
    struct agxw_submit_va_entry *entry;
    struct agxw_submit_owner_resolution *cached_owner;

    if (cache == NULL || cache->storage == NULL || cache->stamp == 0u ||
        resolution == NULL || resolution->walk_status != NTASI_AGX_UAT_OK ||
        agxw_submit_owner_validate(owner) != AGXW_SUBMIT_RESOLUTION_HIT)
        return AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT;
    if (cache->owner_storage == NULL)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    if (token == NULL || token->valid == 0u)
        return AGXW_SUBMIT_RESOLUTION_MISS;
    entry = agxw_submit_resolution_token_entry(cache, resolution, token);
    if (entry == NULL) {
        cache->owner_stale++;
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    }
    cached_owner = &cache->owner_storage->owners[token->slot];
    if (owner->kind == AGXW_SUBMIT_OWNER_SHADOW &&
        entry->value.direct_cache_class_valid != 0u) {
        cache->owner_stale++;
        return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
    }
    if (cached_owner->kind != AGXW_SUBMIT_OWNER_UNKNOWN) {
        if (cached_owner->kind != owner->kind ||
            cached_owner->allocation_identity !=
                owner->allocation_identity ||
            cached_owner->page_index != owner->page_index ||
            cached_owner->generation != owner->generation) {
            cache->owner_stale++;
            return AGXW_SUBMIT_RESOLUTION_ERR_STALE;
        }
        return AGXW_SUBMIT_RESOLUTION_HIT;
    }
    *cached_owner = *owner;
    cache->owner_publishes++;
    return AGXW_SUBMIT_RESOLUTION_HIT;
}
