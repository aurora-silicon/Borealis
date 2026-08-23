/* SPDX-License-Identifier: MIT */

#include "agxw_direct_binding.h"

#include <string.h>

#define AGXW_DIRECT_SLOT_EMPTY 0u
#define AGXW_DIRECT_SLOT_LIVE 1u
#define AGXW_DIRECT_SLOT_TOMBSTONE 2u

static int agxw_wc_binding_certificate_key_valid(
    const struct agxw_wc_binding_certificate_key *key)
{
    return key != NULL && key->vm_identity != (uintptr_t)0u &&
           key->mapping_generation != 0u &&
           key->process_cookie != (uintptr_t)0u &&
           key->process_generation != 0u &&
           key->binding_mutation_generation != 0u && key->vm_id != 0u &&
           key->pfn_conflict_generation != 0u && key->reserved == 0u;
}

int agxw_wc_binding_certificate_match(
    const struct agxw_wc_binding_certificate_key *cached_key,
    const void *cached_ranges, uint32_t cached_range_count,
    const struct agxw_wc_binding_certificate_key *requested_key,
    const void *requested_ranges, uint32_t requested_range_count,
    size_t range_size)
{
    if (cached_key == NULL)
        return AGXW_WC_CERTIFICATE_COLD;
    if (!agxw_wc_binding_certificate_key_valid(cached_key) ||
        !agxw_wc_binding_certificate_key_valid(requested_key) ||
        range_size == 0u ||
        (cached_range_count != 0u && cached_ranges == NULL) ||
        (requested_range_count != 0u && requested_ranges == NULL) ||
        (size_t)cached_range_count > SIZE_MAX / range_size ||
        (size_t)requested_range_count > SIZE_MAX / range_size)
        return AGXW_WC_CERTIFICATE_INVALID;
    if (cached_key->vm_identity != requested_key->vm_identity ||
        cached_key->mapping_generation != requested_key->mapping_generation ||
        cached_key->vm_id != requested_key->vm_id)
        return AGXW_WC_CERTIFICATE_UAT_CHANGED;
    if (cached_key->process_cookie != requested_key->process_cookie ||
        cached_key->process_generation != requested_key->process_generation)
        return AGXW_WC_CERTIFICATE_PROCESS_CHANGED;
    if (cached_key->binding_mutation_generation !=
            requested_key->binding_mutation_generation ||
        cached_key->pfn_conflict_generation !=
            requested_key->pfn_conflict_generation)
        return AGXW_WC_CERTIFICATE_BINDING_CHANGED;
    if (cached_range_count != requested_range_count ||
        (cached_range_count != 0u &&
         memcmp(cached_ranges, requested_ranges,
                (size_t)cached_range_count * range_size) != 0))
        return AGXW_WC_CERTIFICATE_RANGES_CHANGED;
    return AGXW_WC_CERTIFICATE_MATCH;
}

int agxw_wc_binding_certificate_find(
    const struct agxw_wc_binding_certificate_view *views,
    uint32_t view_count,
    const struct agxw_wc_binding_certificate_key *requested_key,
    const void *requested_ranges, uint32_t requested_range_count,
    size_t range_size, uint32_t *matched_view,
    enum agxw_wc_binding_certificate_match *miss_reason)
{
    enum agxw_wc_binding_certificate_match reason =
        AGXW_WC_CERTIFICATE_COLD;
    uint32_t index;

    if (matched_view != NULL)
        *matched_view = UINT32_MAX;
    if (miss_reason != NULL)
        *miss_reason = AGXW_WC_CERTIFICATE_INVALID;
    if (views == NULL || view_count == 0u ||
        !agxw_wc_binding_certificate_key_valid(requested_key) ||
        requested_range_count == 0u || requested_ranges == NULL ||
        range_size == 0u ||
        (size_t)requested_range_count > SIZE_MAX / range_size ||
        matched_view == NULL || miss_reason == NULL)
        return AGXW_WC_CERTIFICATE_INVALID;
    for (index = 0u; index < view_count; index++) {
        int match = agxw_wc_binding_certificate_match(
            views[index].key, views[index].ranges,
            views[index].range_count, requested_key, requested_ranges,
            requested_range_count, range_size);

        if (match == AGXW_WC_CERTIFICATE_MATCH) {
            *matched_view = index;
            *miss_reason = AGXW_WC_CERTIFICATE_MATCH;
            return AGXW_WC_CERTIFICATE_MATCH;
        }
        /* A resident certificate with the current topology but another exact
         * vector is the most useful miss diagnosis. Stale topology is next;
         * empty ways remain a cold miss. */
        if (match == AGXW_WC_CERTIFICATE_RANGES_CHANGED ||
            (reason == AGXW_WC_CERTIFICATE_COLD &&
             match != AGXW_WC_CERTIFICATE_COLD)) {
            reason = (enum agxw_wc_binding_certificate_match)match;
        }
    }
    *miss_reason = reason;
    return reason;
}

int agxw_wc_binding_certificate_pages_eligible(
    uint64_t pages, uint64_t direct_pages, uint64_t shadow_pages,
    uint64_t unmapped_pages, uint64_t writeback_pages,
    uint64_t writecombined_pages)
{
    return pages != 0u && direct_pages == pages && shadow_pages == 0u &&
           unmapped_pages == 0u && writeback_pages == 0u &&
           writecombined_pages == pages;
}

int agxw_wc_binding_certificate_census_valid(
    const struct agxw_wc_binding_certificate_census *census)
{
    /* The exact WC path orders each PFN accepted as unique once; the seen
     * table removes duplicates. A certificate must reproduce that equality
     * exactly. Seen-table overflow is not a proof of uniqueness, so it stays
     * on the exact path instead of being persisted. */
    if (census == NULL || census->candidate_pages == 0u ||
        census->unique_pages == 0u ||
        census->candidate_pages < census->duplicate_pages ||
        census->candidate_pages - census->duplicate_pages !=
            census->unique_pages ||
        census->overflow_pages != 0u ||
        census->ordered_pages != census->unique_pages)
        return 0;
    return 1;
}

static uint64_t agxw_direct_mix64(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31;
    return value;
}

static int agxw_direct_power_of_two(uint32_t value)
{
    return value >= 8u && (value & (value - 1u)) == 0u;
}

static int agxw_direct_key_valid(const struct agxw_direct_binding_key *key)
{
    return key != NULL && key->process_cookie != (uintptr_t)0u &&
           key->process_generation != 0u &&
           key->gpu_va != 0u &&
           (key->gpu_va & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) == 0u;
}

static uint32_t agxw_direct_binding_hash(
    const struct agxw_direct_binding_key *key, uint32_t capacity)
{
    uint64_t value = (uint64_t)key->process_cookie;

    value ^= agxw_direct_mix64(key->process_generation);
    value ^= agxw_direct_mix64(key->gpu_va >> AGXW_DIRECT_BINDING_PAGE_SHIFT);
    return (uint32_t)(agxw_direct_mix64(value) & (capacity - 1u));
}

static int agxw_direct_key_equal(
    const struct agxw_direct_binding_key *left,
    const struct agxw_direct_binding_key *right)
{
    return left->process_cookie == right->process_cookie &&
           left->process_generation == right->process_generation &&
           left->gpu_va == right->gpu_va;
}

static int agxw_direct_binding_slot(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint32_t *slot,
    int *found)
{
    uint32_t first_tombstone = UINT32_MAX;
    uint32_t current;
    uint32_t probes;

    if (registry == NULL || key == NULL || slot == NULL || found == NULL ||
        registry->bindings == NULL ||
        !agxw_direct_power_of_two(registry->binding_capacity))
        return AGXW_DIRECT_BINDING_INVALID;
    current = agxw_direct_binding_hash(key, registry->binding_capacity);
    for (probes = 0u; probes < registry->binding_capacity; probes++) {
        const struct agxw_direct_binding_entry *entry =
            &registry->bindings[current];

        if (entry->state == AGXW_DIRECT_SLOT_EMPTY) {
            *slot = first_tombstone != UINT32_MAX ? first_tombstone : current;
            *found = 0;
            return AGXW_DIRECT_BINDING_OK;
        }
        if (entry->state == AGXW_DIRECT_SLOT_TOMBSTONE) {
            if (first_tombstone == UINT32_MAX)
                first_tombstone = current;
        } else if (entry->state == AGXW_DIRECT_SLOT_LIVE &&
                   agxw_direct_key_equal(&entry->key, key)) {
            *slot = current;
            *found = 1;
            return AGXW_DIRECT_BINDING_OK;
        } else if (entry->state != AGXW_DIRECT_SLOT_LIVE) {
            return AGXW_DIRECT_BINDING_INVALID;
        }
        current = (current + 1u) & (registry->binding_capacity - 1u);
    }
    if (first_tombstone != UINT32_MAX) {
        *slot = first_tombstone;
        *found = 0;
        return AGXW_DIRECT_BINDING_OK;
    }
    return AGXW_DIRECT_BINDING_FULL;
}

static int agxw_direct_pfn_slot(
    const struct agxw_direct_binding_registry *registry,
    uint64_t pfn,
    uint32_t *slot,
    int *found)
{
    uint32_t first_tombstone = UINT32_MAX;
    uint32_t current;
    uint32_t probes;

    if (registry == NULL || slot == NULL || found == NULL || pfn == 0u ||
        registry->pfns == NULL ||
        !agxw_direct_power_of_two(registry->pfn_capacity))
        return AGXW_DIRECT_BINDING_INVALID;
    current = (uint32_t)(agxw_direct_mix64(pfn) &
                         (registry->pfn_capacity - 1u));
    for (probes = 0u; probes < registry->pfn_capacity; probes++) {
        const struct agxw_direct_pfn_entry *entry = &registry->pfns[current];

        if (entry->state == AGXW_DIRECT_SLOT_EMPTY) {
            *slot = first_tombstone != UINT32_MAX ? first_tombstone : current;
            *found = 0;
            return AGXW_DIRECT_BINDING_OK;
        }
        if (entry->state == AGXW_DIRECT_SLOT_TOMBSTONE) {
            if (first_tombstone == UINT32_MAX)
                first_tombstone = current;
        } else if (entry->state == AGXW_DIRECT_SLOT_LIVE &&
                   entry->pfn == pfn) {
            *slot = current;
            *found = 1;
            return AGXW_DIRECT_BINDING_OK;
        } else if (entry->state != AGXW_DIRECT_SLOT_LIVE) {
            return AGXW_DIRECT_BINDING_INVALID;
        }
        current = (current + 1u) & (registry->pfn_capacity - 1u);
    }
    if (first_tombstone != UINT32_MAX) {
        *slot = first_tombstone;
        *found = 0;
        return AGXW_DIRECT_BINDING_OK;
    }
    return AGXW_DIRECT_BINDING_FULL;
}

static int agxw_direct_pfn_add(
    struct agxw_direct_binding_registry *registry,
    uint64_t pfn,
    enum agxw_direct_cache_class cache_class)
{
    struct agxw_direct_pfn_entry *entry;
    uint32_t slot;
    int found;
    int result = agxw_direct_pfn_slot(registry, pfn, &slot, &found);

    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    entry = &registry->pfns[slot];
    if (!found) {
        if (entry->state == AGXW_DIRECT_SLOT_TOMBSTONE)
            registry->pfn_tombstones--;
        memset(entry, 0, sizeof(*entry));
        entry->pfn = pfn;
        entry->state = AGXW_DIRECT_SLOT_LIVE;
        registry->pfn_live++;
    }
    if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
        if (entry->writeback_refs == UINT32_MAX)
            return AGXW_DIRECT_BINDING_FULL;
        entry->writeback_refs++;
    } else if (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED) {
        if (entry->writecombined_refs == UINT32_MAX)
            return AGXW_DIRECT_BINDING_FULL;
        entry->writecombined_refs++;
    } else {
        return AGXW_DIRECT_BINDING_INVALID;
    }
    return AGXW_DIRECT_BINDING_OK;
}

static int agxw_direct_pfn_remove(
    struct agxw_direct_binding_registry *registry,
    uint64_t pfn,
    enum agxw_direct_cache_class cache_class)
{
    struct agxw_direct_pfn_entry *entry;
    uint32_t slot;
    int found;
    int result = agxw_direct_pfn_slot(registry, pfn, &slot, &found);

    if (result != AGXW_DIRECT_BINDING_OK || !found)
        return AGXW_DIRECT_BINDING_STALE;
    entry = &registry->pfns[slot];
    if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
        if (entry->writeback_refs == 0u)
            return AGXW_DIRECT_BINDING_STALE;
        entry->writeback_refs--;
    } else if (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED) {
        if (entry->writecombined_refs == 0u)
            return AGXW_DIRECT_BINDING_STALE;
        entry->writecombined_refs--;
    } else {
        return AGXW_DIRECT_BINDING_INVALID;
    }
    if (entry->writeback_refs == 0u && entry->writecombined_refs == 0u) {
        memset(entry, 0, sizeof(*entry));
        entry->state = AGXW_DIRECT_SLOT_TOMBSTONE;
        registry->pfn_live--;
        registry->pfn_tombstones++;
    }
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_pfn_conflicts(
    const struct agxw_direct_binding_registry *registry,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class)
{
    uint32_t subpage;

    if (registry == NULL || physical_address == 0u ||
        (physical_address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        cache_class < AGXW_DIRECT_CACHE_WRITEBACK ||
        cache_class > AGXW_DIRECT_CACHE_WRITECOMBINED)
        return AGXW_DIRECT_BINDING_INVALID;
    for (subpage = 0u; subpage < AGXW_DIRECT_BINDING_SUBPAGES; subpage++) {
        uint64_t pfn = (physical_address >>
                        AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + subpage;
        uint32_t slot;
        int found;
        int result = agxw_direct_pfn_slot(
            registry, pfn, &slot, &found);

        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
        if (!found)
            continue;
        if ((cache_class == AGXW_DIRECT_CACHE_WRITEBACK &&
             registry->pfns[slot].writecombined_refs != 0u) ||
            (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
             registry->pfns[slot].writeback_refs != 0u))
            return 1;
    }
    return 0;
}

int agxw_direct_binding_registry_key_conflicts(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key)
{
    const struct agxw_direct_binding_entry *entry;
    uint32_t slot;
    int found;
    int result;

    if (registry == NULL || !agxw_direct_key_valid(key))
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(registry, key, &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return 0;
    entry = &registry->bindings[slot];
    return agxw_direct_binding_registry_pfn_conflicts(
        registry, entry->physical_address,
        (enum agxw_direct_cache_class)entry->cache_class);
}

static int agxw_direct_binding_remove_slot(
    struct agxw_direct_binding_registry *registry, uint32_t slot)
{
    struct agxw_direct_binding_entry *entry;
    uint32_t subpage;

    if (registry == NULL || slot >= registry->binding_capacity)
        return AGXW_DIRECT_BINDING_INVALID;
    entry = &registry->bindings[slot];
    if (entry->state != AGXW_DIRECT_SLOT_LIVE)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    for (subpage = 0u; subpage < AGXW_DIRECT_BINDING_SUBPAGES; subpage++) {
        uint64_t pfn = (entry->physical_address >>
                        AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + subpage;
        int result = agxw_direct_pfn_remove(
            registry, pfn,
            (enum agxw_direct_cache_class)entry->cache_class);

        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
    }
    memset(entry, 0, sizeof(*entry));
    entry->state = AGXW_DIRECT_SLOT_TOMBSTONE;
    registry->binding_live--;
    registry->binding_tombstones++;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_init(
    struct agxw_direct_binding_registry *registry,
    struct agxw_direct_binding_entry *bindings,
    uint32_t binding_capacity,
    struct agxw_direct_pfn_entry *pfns,
    uint32_t pfn_capacity)
{
    if (registry == NULL || bindings == NULL || pfns == NULL ||
        !agxw_direct_power_of_two(binding_capacity) ||
        !agxw_direct_power_of_two(pfn_capacity) ||
        (uint64_t)pfn_capacity <
            (uint64_t)binding_capacity * AGXW_DIRECT_BINDING_SUBPAGES)
        return AGXW_DIRECT_BINDING_INVALID;
    memset(bindings, 0, (size_t)binding_capacity * sizeof(*bindings));
    memset(pfns, 0, (size_t)pfn_capacity * sizeof(*pfns));
    memset(registry, 0, sizeof(*registry));
    registry->bindings = bindings;
    registry->pfns = pfns;
    registry->binding_capacity = binding_capacity;
    registry->pfn_capacity = pfn_capacity;
    registry->next_binding_generation = 1u;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_publish(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class,
    uint64_t *binding_generation)
{
    struct agxw_direct_binding_entry next;
    uint32_t binding_slot;
    uint32_t pfn_slot;
    uint32_t subpage;
    int found;
    int result;

    if (binding_generation != NULL)
        *binding_generation = 0u;
    if (registry == NULL || !agxw_direct_key_valid(key) ||
        allocation_cookie == (uintptr_t)0u || allocation_generation == 0u ||
        physical_address == 0u ||
        (physical_address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        cache_class < AGXW_DIRECT_CACHE_WRITEBACK ||
        cache_class > AGXW_DIRECT_CACHE_WRITECOMBINED)
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(
        registry, key, &binding_slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    /* Prove all four exact PFN-index insertions before mutating either index.
     * A replacement may already own the same PFN/class reference, so that
     * reference will be removed before the new one is added and does not make
     * a saturated counter fail spuriously. */
    for (subpage = 0u; subpage < AGXW_DIRECT_BINDING_SUBPAGES; subpage++) {
        uint64_t pfn = (physical_address >>
                        AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + subpage;
        const struct agxw_direct_binding_entry *old =
            &registry->bindings[binding_slot];
        int old_owns_reference =
            old->state == AGXW_DIRECT_SLOT_LIVE &&
            old->physical_address == physical_address &&
            old->cache_class == (uint8_t)cache_class;

        result = agxw_direct_pfn_slot(registry, pfn, &pfn_slot, &found);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
        if (found && !old_owns_reference &&
            ((cache_class == AGXW_DIRECT_CACHE_WRITEBACK &&
              registry->pfns[pfn_slot].writeback_refs == UINT32_MAX) ||
             (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
              registry->pfns[pfn_slot].writecombined_refs == UINT32_MAX)))
            return AGXW_DIRECT_BINDING_FULL;
    }
    if (registry->next_binding_generation == UINT64_MAX)
        return AGXW_DIRECT_BINDING_FULL;
    if (registry->bindings[binding_slot].state == AGXW_DIRECT_SLOT_LIVE) {
        result = agxw_direct_binding_remove_slot(registry, binding_slot);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
    }
    for (subpage = 0u; subpage < AGXW_DIRECT_BINDING_SUBPAGES; subpage++) {
        uint64_t pfn = (physical_address >>
                        AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + subpage;

        result = agxw_direct_pfn_add(registry, pfn, cache_class);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
    }
    memset(&next, 0, sizeof(next));
    next.key = *key;
    next.allocation_cookie = allocation_cookie;
    next.allocation_generation = allocation_generation;
    next.physical_address = physical_address;
    next.binding_generation = registry->next_binding_generation++;
    next.cache_class = (uint8_t)cache_class;
    next.state = AGXW_DIRECT_SLOT_LIVE;
    if (registry->bindings[binding_slot].state == AGXW_DIRECT_SLOT_TOMBSTONE)
        registry->binding_tombstones--;
    registry->bindings[binding_slot] = next;
    registry->binding_live++;
    if (binding_generation != NULL)
        *binding_generation = next.binding_generation;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_remove(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key)
{
    uint32_t slot;
    int found;
    int result;

    if (registry == NULL || !agxw_direct_key_valid(key))
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(registry, key, &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    return agxw_direct_binding_remove_slot(registry, slot);
}

uint32_t agxw_direct_binding_registry_remove_process(
    struct agxw_direct_binding_registry *registry,
    uintptr_t process_cookie,
    uint64_t process_generation)
{
    uint32_t removed = 0u;
    uint32_t slot;

    if (registry == NULL || process_cookie == (uintptr_t)0u ||
        process_generation == 0u)
        return 0u;
    for (slot = 0u; slot < registry->binding_capacity; slot++) {
        struct agxw_direct_binding_entry *entry = &registry->bindings[slot];

        if (entry->state != AGXW_DIRECT_SLOT_LIVE ||
            entry->key.process_cookie != process_cookie ||
            entry->key.process_generation != process_generation)
            continue;
        if (agxw_direct_binding_remove_slot(registry, slot) !=
            AGXW_DIRECT_BINDING_OK)
            return removed;
        removed++;
    }
    return removed;
}

uint32_t agxw_direct_binding_registry_remove_allocation(
    struct agxw_direct_binding_registry *registry,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation)
{
    uint32_t removed = 0u;
    uint32_t slot;

    if (registry == NULL || allocation_cookie == (uintptr_t)0u ||
        allocation_generation == 0u)
        return 0u;
    for (slot = 0u; slot < registry->binding_capacity; slot++) {
        struct agxw_direct_binding_entry *entry = &registry->bindings[slot];

        if (entry->state != AGXW_DIRECT_SLOT_LIVE ||
            entry->allocation_cookie != allocation_cookie ||
            entry->allocation_generation != allocation_generation)
            continue;
        if (agxw_direct_binding_remove_slot(registry, slot) !=
            AGXW_DIRECT_BINDING_OK)
            return removed;
        removed++;
    }
    return removed;
}

int agxw_direct_binding_registry_lookup(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint64_t physical_address,
    enum agxw_direct_cache_class *cache_class,
    uint64_t *binding_generation,
    uintptr_t *allocation_cookie,
    uint64_t *allocation_generation)
{
    const struct agxw_direct_binding_entry *entry;
    uint32_t slot;
    uint32_t subpage;
    int found;
    int result;

    if (cache_class != NULL)
        *cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (binding_generation != NULL)
        *binding_generation = 0u;
    if (allocation_cookie != NULL)
        *allocation_cookie = (uintptr_t)0u;
    if (allocation_generation != NULL)
        *allocation_generation = 0u;
    if (registry == NULL || !agxw_direct_key_valid(key) ||
        physical_address == 0u ||
        (physical_address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        cache_class == NULL)
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(registry, key, &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    entry = &registry->bindings[slot];
    if (entry->state != AGXW_DIRECT_SLOT_LIVE ||
        entry->physical_address != physical_address ||
        entry->allocation_cookie == (uintptr_t)0u ||
        entry->allocation_generation == 0u ||
        entry->binding_generation == 0u ||
        (entry->cache_class != AGXW_DIRECT_CACHE_WRITEBACK &&
         entry->cache_class != AGXW_DIRECT_CACHE_WRITECOMBINED))
        return AGXW_DIRECT_BINDING_STALE;
    for (subpage = 0u; subpage < AGXW_DIRECT_BINDING_SUBPAGES; subpage++) {
        const struct agxw_direct_pfn_entry *pfn_entry;
        uint64_t pfn = (physical_address >>
                        AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + subpage;
        uint32_t pfn_slot;

        result = agxw_direct_pfn_slot(
            registry, pfn, &pfn_slot, &found);
        if (result != AGXW_DIRECT_BINDING_OK || !found)
            return AGXW_DIRECT_BINDING_STALE;
        pfn_entry = &registry->pfns[pfn_slot];
        if (pfn_entry->state != AGXW_DIRECT_SLOT_LIVE ||
            pfn_entry->pfn != pfn)
            return AGXW_DIRECT_BINDING_STALE;
        if (pfn_entry->writeback_refs != 0u &&
            pfn_entry->writecombined_refs != 0u)
            return AGXW_DIRECT_BINDING_CONFLICT;
        if ((entry->cache_class == AGXW_DIRECT_CACHE_WRITEBACK &&
             pfn_entry->writeback_refs == 0u) ||
            (entry->cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
             pfn_entry->writecombined_refs == 0u))
            return AGXW_DIRECT_BINDING_STALE;
    }
    *cache_class = (enum agxw_direct_cache_class)entry->cache_class;
    if (binding_generation != NULL)
        *binding_generation = entry->binding_generation;
    if (allocation_cookie != NULL)
        *allocation_cookie = entry->allocation_cookie;
    if (allocation_generation != NULL)
        *allocation_generation = entry->allocation_generation;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_rehash(
    struct agxw_direct_binding_registry *destination,
    const struct agxw_direct_binding_registry *source)
{
    uint32_t slot;

    if (destination == NULL || source == NULL ||
        destination->bindings == NULL || destination->pfns == NULL ||
        source->bindings == NULL || source->pfns == NULL ||
        destination->binding_capacity <= source->binding_live ||
        destination->pfn_capacity <= source->pfn_live)
        return AGXW_DIRECT_BINDING_INVALID;
    for (slot = 0u; slot < source->binding_capacity; slot++) {
        const struct agxw_direct_binding_entry *entry =
            &source->bindings[slot];
        int result;

        if (entry->state != AGXW_DIRECT_SLOT_LIVE)
            continue;
        result = agxw_direct_binding_registry_publish(
            destination, &entry->key, entry->allocation_cookie,
            entry->allocation_generation, entry->physical_address,
            (enum agxw_direct_cache_class)entry->cache_class, NULL);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
        {
            uint32_t destination_slot;
            int found;

            result = agxw_direct_binding_slot(
                destination, &entry->key, &destination_slot, &found);
            if (result != AGXW_DIRECT_BINDING_OK || !found)
                return AGXW_DIRECT_BINDING_STALE;
            destination->bindings[destination_slot].binding_generation =
                entry->binding_generation;
        }
    }
    if (destination->next_binding_generation <
        source->next_binding_generation)
        destination->next_binding_generation =
            source->next_binding_generation;
    return AGXW_DIRECT_BINDING_OK;
}
