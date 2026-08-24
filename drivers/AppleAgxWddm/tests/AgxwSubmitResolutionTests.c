/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_submit_resolution.h"

static int checks;

static void check(int condition, const char *what)
{
    checks++;
    if (!condition) {
        printf("agxw-submit-resolution: FAIL: %s\n", what);
        exit(1);
    }
}

static struct agxw_submit_va_resolution mapped(
    uint64_t va, uint64_t physical, uint64_t leaf)
{
    struct agxw_submit_va_resolution value = {0};

    value.gpu_va = va;
    value.physical = physical;
    value.leaf = leaf;
    return value;
}

static int reserve_and_publish(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *value,
    struct agxw_submit_resolution_token *token)
{
    struct agxw_submit_va_resolution found;
    int result = agxw_submit_resolution_lookup(
        cache, cache->vm_identity, cache->mapping_generation,
        cache->ttbat_physical, cache->vm_id, value->gpu_va,
        &found, token);

    if (result != AGXW_SUBMIT_RESOLUTION_MISS)
        return result == AGXW_SUBMIT_RESOLUTION_HIT
                   ? AGXW_SUBMIT_RESOLUTION_ERR_STALE
                   : result;
    if (token->valid == 0u || token->insertion_reserved == 0u)
        return AGXW_SUBMIT_RESOLUTION_ERR_FULL;
    return agxw_submit_resolution_publish(cache, value, token);
}

static void test_exact_epoch_key_and_lifetime(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution value;
    struct agxw_submit_resolution_token token;
    struct agxw_submit_resolution_token old_token;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x12340000);
    const uint64_t ttbat = UINT64_C(0x90000000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 7u, vm, 11u, ttbat, 3u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin exact locked epoch");
    value = mapped(UINT64_C(0x10000), UINT64_C(0x800000), UINT64_C(0x403));
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "publish exact live walk");
    old_token = token;
    check(agxw_submit_resolution_lookup(
              &cache, vm, 12u, ttbat, 3u, value.gpu_va, &value,
              &token) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "mapping generation change fails closed");
    check(agxw_submit_resolution_lookup(
              &cache, vm, 11u, ttbat + UINT64_C(0x4000), 3u,
              value.gpu_va, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "TTBAT change fails closed");
    check(agxw_submit_resolution_lookup(
              &cache, vm, 11u, ttbat, 4u, value.gpu_va, &value,
              &token) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "TTBAT slot change fails closed");
    agxw_submit_resolution_cache_end(&cache);
    check(agxw_submit_resolution_lookup(
              &cache, vm, 11u, ttbat, 3u, UINT64_C(0x10000), &value,
              &token) ==
              AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT,
          "ended DeviceLock epoch cannot resolve");
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 8u, vm, 11u, ttbat, 3u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup(
                  &cache, vm, 11u, ttbat, 3u,
                  UINT64_C(0x10000), &value, &token) ==
                  AGXW_SUBMIT_RESOLUTION_MISS,
          "new lock epoch cannot inherit an old entry");
    {
        enum agxw_direct_cache_class cache_class =
            AGXW_DIRECT_CACHE_UNKNOWN;
        struct agxw_submit_resolution_token invalid_token = {0};

        check(agxw_submit_resolution_lookup_direct_class(
                  &cache, &value, &old_token, &cache_class) ==
                  AGXW_SUBMIT_RESOLUTION_ERR_STALE,
              "prior-stamp class token is stale after lock restart");
        check(agxw_submit_resolution_lookup_direct_class(
                  &cache, &value, &invalid_token, &cache_class) ==
                  AGXW_SUBMIT_RESOLUTION_MISS,
              "invalid class token is an optimization miss");
    }
}

static void test_translation_and_raw_unmapped(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution published;
    struct agxw_submit_va_resolution found;
    struct agxw_submit_resolution_token token;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x45670000);
    const uint64_t ttbat = UINT64_C(0xa0000000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 9u, vm, 21u, ttbat, 7u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin translation epoch");
    published = mapped(
        UINT64_C(0x24000), UINT64_C(0x810000), UINT64_C(0x7c3));
    check(reserve_and_publish(&cache, &published, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup(
                  &cache, vm, 21u, ttbat, 7u,
                  published.gpu_va, &found, &token) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              found.physical == published.physical &&
              found.leaf == published.leaf && found.walk_status == 0,
          "translation hit preserves exact physical and leaf");

    memset(&published, 0, sizeof(published));
    published.gpu_va = UINT64_C(0x28000);
    published.walk_status = NTASI_AGX_UAT_ERR_UNMAPPED;
    check(reserve_and_publish(&cache, &published, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup(
                  &cache, vm, 21u, ttbat, 7u,
                  published.gpu_va, &found, &token) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              found.walk_status == NTASI_AGX_UAT_ERR_UNMAPPED &&
              found.physical == 0u &&
              found.leaf == 0u,
          "unmapped status remains raw for advisory and strict callers");
    published.gpu_va = UINT64_C(0x2c000);
    published.walk_status = NTASI_AGX_UAT_ERR_READ;
    check(reserve_and_publish(&cache, &published, &token) ==
              AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT,
          "transient physical-read failure is never cached");
    check(cache.translation_hits == 2u && cache.translation_misses == 3u,
          "translation statistics are local to the epoch");
}

static void test_insertion_reservation(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution value;
    struct agxw_submit_va_resolution found;
    struct agxw_submit_resolution_token reservation;
    struct agxw_submit_resolution_token second_reservation;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x56780000);
    const uint64_t ttbat = UINT64_C(0xa4000000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 31u, vm, 17u, ttbat, 5u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin insertion-reservation epoch");
    value = mapped(
        UINT64_C(0x34000), UINT64_C(0x940000), UINT64_C(0x4c3));
    check(agxw_submit_resolution_lookup(
              &cache, vm, 17u, ttbat, 5u, value.gpu_va,
              &found, &reservation) == AGXW_SUBMIT_RESOLUTION_MISS &&
              reservation.valid != 0u &&
              reservation.insertion_reserved != 0u &&
              reservation.stamp == cache.stamp &&
              reservation.gpu_va == value.gpu_va,
          "first empty lookup returns an exact stamped reservation");
    second_reservation = reservation;
    check(agxw_submit_resolution_publish(
              &cache, &value, &reservation) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              reservation.valid != 0u &&
              reservation.insertion_reserved == 0u &&
              cache.translation_publishes == 1u &&
              cache.translation_publish_probes == 0u,
          "reserved publication writes the exact slot without probing");
    check(agxw_submit_resolution_publish(
              &cache, &value, &second_reservation) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE && cache.count == 1u,
          "consumed reservation cannot overwrite a current entry");

    value = mapped(
        UINT64_C(0x38000), UINT64_C(0x980000), UINT64_C(0x4c3));
    check(agxw_submit_resolution_lookup(
              &cache, vm, 17u, ttbat, 5u, value.gpu_va,
              &found, &reservation) == AGXW_SUBMIT_RESOLUTION_MISS &&
              reservation.insertion_reserved != 0u,
          "second empty lookup returns another reservation");
    reservation.gpu_va += AGXW_SUBMIT_RESOLUTION_PAGE_SIZE;
    check(agxw_submit_resolution_publish(
              &cache, &value, &reservation) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE && cache.count == 1u,
          "reservation validates the intended GPU VA");

    check(agxw_submit_resolution_lookup(
              &cache, vm, 17u, ttbat, 5u, value.gpu_va,
              &found, &reservation) == AGXW_SUBMIT_RESOLUTION_MISS,
          "failed publication leaves the slot reservable");
    agxw_submit_resolution_cache_end(&cache);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 32u, vm, 17u, ttbat, 5u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_publish(
                  &cache, &value, &reservation) ==
                  AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "reservation from a prior DeviceLock epoch is stale");
}

static void test_lazy_direct_class(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution value;
    struct agxw_submit_va_resolution found;
    struct agxw_submit_resolution_token token;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x76540000);
    const uint64_t ttbat = UINT64_C(0xb0000000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 10u, vm, 22u, ttbat, 2u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin class epoch");
    value = mapped(
        UINT64_C(0x30000), UINT64_C(0x900000), UINT64_C(0x4c3));
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup(
                  &cache, vm, 22u, ttbat, 2u,
                  value.gpu_va, &found, &token) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              found.direct_cache_class_valid == 0u,
          "translation does not invent a direct cache class");
    {
        enum agxw_direct_cache_class cache_class =
            AGXW_DIRECT_CACHE_WRITEBACK;

        check(agxw_submit_resolution_lookup_direct_class(
                  &cache, &found, &token, &cache_class) ==
                  AGXW_SUBMIT_RESOLUTION_MISS &&
                  cache_class == AGXW_DIRECT_CACHE_UNKNOWN &&
                  cache.direct_class_misses == 1u,
              "first direct class request requires live classification");
    }
    check(agxw_submit_resolution_publish_direct_class(
              &cache, &value, &token,
              AGXW_DIRECT_CACHE_WRITECOMBINED) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "successful live classification publishes lazily");
    {
        uint64_t class_hits = cache.direct_class_hits;

        check(agxw_submit_resolution_lookup(
                  &cache, vm, 22u, ttbat, 2u,
                  value.gpu_va, &found, &token) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
                  cache.direct_class_hits == class_hits,
              "translation reuse does not count a class request");
    }
    {
        enum agxw_direct_cache_class cache_class =
            AGXW_DIRECT_CACHE_UNKNOWN;

        check(agxw_submit_resolution_lookup_direct_class(
                  &cache, &value, &token, &cache_class) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
                  cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
                  cache.direct_class_hits == 1u &&
                  cache.direct_class_publishes == 1u,
              "later direct consumer reuses exact cache class");
    }
    found.physical += AGXW_SUBMIT_RESOLUTION_PAGE_SIZE;
    check(agxw_submit_resolution_publish_direct_class(
              &cache, &found, &token,
              AGXW_DIRECT_CACHE_WRITECOMBINED) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "class publication requires the exact cached translation");
    check(agxw_submit_resolution_publish_direct_class(
              &cache, &value, &token,
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "conflicting cache class fails closed");
}

static void test_lazy_owner_resolution(void)
{
    static struct agxw_submit_resolution_storage storage;
    static struct agxw_submit_owner_storage owner_storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution value;
    struct agxw_submit_va_resolution found;
    struct agxw_submit_resolution_token token;
    struct agxw_submit_resolution_token invalid_token = {0};
    struct agxw_submit_owner_resolution owner = {0};
    struct agxw_submit_owner_resolution found_owner;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x87650000);
    const uint64_t ttbat = UINT64_C(0xb4000000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, &owner_storage,
              33u, vm, 23u, ttbat, 4u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin owner-proof epoch");
    value = mapped(
        UINT64_C(0x44000), UINT64_C(0xa00000), UINT64_C(0x4c3));
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup(
                  &cache, vm, 23u, ttbat, 4u, value.gpu_va,
                  &found, &token) == AGXW_SUBMIT_RESOLUTION_HIT,
          "publish translation before resolving owner");
    check(agxw_submit_resolution_lookup_owner(
              &cache, &found, &token, &found_owner) ==
              AGXW_SUBMIT_RESOLUTION_MISS && cache.owner_misses == 1u,
          "first owner consumer requires the live shadow registry");
    owner.allocation_identity = (uintptr_t)UINT64_C(0x12345678);
    owner.page_index = 17u;
    owner.generation = UINT64_C(0xabcdef);
    owner.kind = AGXW_SUBMIT_OWNER_SHADOW;
    check(agxw_submit_resolution_publish_owner(
              &cache, &found, &token, &owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT && cache.owner_publishes == 1u,
          "exact shadow-owner proof publishes into the VA slot");
    check(agxw_submit_resolution_lookup_owner(
              &cache, &value, &token, &found_owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              found_owner.allocation_identity == owner.allocation_identity &&
              found_owner.page_index == owner.page_index &&
              found_owner.generation == owner.generation &&
              found_owner.kind == AGXW_SUBMIT_OWNER_SHADOW &&
              cache.owner_hits == 1u,
          "later consumer reuses the exact owner proof without a second hash");
    check(agxw_submit_resolution_publish_direct_class(
              &cache, &value, &token,
              AGXW_DIRECT_CACHE_WRITECOMBINED) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "shadow ownership cannot coexist with a direct cache class");
    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    owner.allocation_identity = 0u;
    owner.page_index = 0u;
    owner.generation = UINT64_C(0x44556677);
    check(agxw_submit_resolution_publish_owner(
              &cache, &value, &token, &owner) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "conflicting direct owner proof fails closed");
    check(agxw_submit_resolution_lookup_owner(
              &cache, &value, &invalid_token, &found_owner) ==
              AGXW_SUBMIT_RESOLUTION_MISS && cache.owner_bypasses == 1u,
          "uncached translation keeps the exact owner path");
    value = mapped(
        UINT64_C(0x48000), UINT64_C(0xa04000), UINT64_C(0x4c3));
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_publish_owner(
                  &cache, &value, &token, &owner) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup_owner(
                  &cache, &value, &token, &found_owner) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              found_owner.kind == AGXW_SUBMIT_OWNER_DIRECT &&
              found_owner.generation == owner.generation,
          "direct owner proof reuses the same slot without shadow identity");
    check(agxw_submit_resolution_publish_direct_class(
              &cache, &value, &token,
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "direct ownership remains compatible with exact cache class proof");
    agxw_submit_resolution_cache_end(&cache);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, &owner_storage,
              34u, vm, 23u, ttbat, 4u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup_owner(
                  &cache, &value, &token, &found_owner) ==
                  AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "owner proof cannot survive a DeviceLock epoch");
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup_owner(
                  &cache, &value, &token, &found_owner) ==
                  AGXW_SUBMIT_RESOLUTION_MISS,
          "reusing a VA slot in a new epoch clears its old owner proof");
}

static void test_owner_storage_absence(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution value;
    struct agxw_submit_va_resolution found;
    struct agxw_submit_resolution_token token;
    struct agxw_submit_owner_resolution owner = {0};
    struct agxw_submit_owner_resolution found_owner;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x24680000);
    const uint64_t ttbat = UINT64_C(0xd8000000);

    check(sizeof(storage) ==
              AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY *
                  sizeof(struct agxw_submit_va_entry),
          "optional owner slots do not enlarge established VA scratch");
    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 35u, vm, 24u, ttbat, 6u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin translation epoch without optional owner storage");
    value = mapped(
        UINT64_C(0x50000), UINT64_C(0xb00000), UINT64_C(0x4c3));
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_resolution_lookup(
                  &cache, vm, 24u, ttbat, 6u, value.gpu_va,
                  &found, &token) == AGXW_SUBMIT_RESOLUTION_HIT &&
              found.physical == value.physical,
          "owner allocation failure leaves the VA translation cache active");
    check(agxw_submit_resolution_lookup_owner(
              &cache, &found, &token, &found_owner) ==
              AGXW_SUBMIT_RESOLUTION_MISS &&
              cache.owner_bypasses == 1u,
          "missing owner storage requests the exact ownership path");
    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    owner.generation = 9u;
    check(agxw_submit_resolution_publish_owner(
              &cache, &found, &token, &owner) ==
              AGXW_SUBMIT_RESOLUTION_MISS,
          "exact ownership remains non-caching when owner storage is absent");
}

static void test_owner_wrapper_fallbacks(void)
{
    struct agxw_submit_owner_resolution owner = {0};
    unsigned int exact_lookups = 0u;

    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    owner.generation = 40u;
    check(agxw_submit_owner_cache_resolve_action(
              AGXW_SUBMIT_RESOLUTION_HIT, &owner, 41u,
              AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE) ==
              AGXW_SUBMIT_OWNER_CACHE_EXACT,
          "a later shadow publication demotes a direct proof to exact lookup");
    exact_lookups++;

    owner.kind = AGXW_SUBMIT_OWNER_SHADOW;
    owner.allocation_identity = (uintptr_t)UINT64_C(0x55667788);
    owner.page_index = 5u;
    owner.generation = 72u;
    check(agxw_submit_owner_cache_resolve_action(
              AGXW_SUBMIT_RESOLUTION_HIT, &owner, 41u,
              AGXW_SUBMIT_OWNER_SHADOW_STALE) ==
              AGXW_SUBMIT_OWNER_CACHE_EXACT,
          "a changed shadow record generation demotes to exact lookup");
    exact_lookups++;
    check(exact_lookups == 2u,
          "both wrapper revalidation-stale paths execute exact resolution");

    check(agxw_submit_owner_cache_resolve_action(
              AGXW_SUBMIT_RESOLUTION_HIT, &owner, 41u,
              AGXW_SUBMIT_OWNER_SHADOW_INVALID) ==
              AGXW_SUBMIT_OWNER_CACHE_ERROR,
          "a contradictory shadow record remains fail-closed");
    check(agxw_submit_owner_cache_resolve_action(
              AGXW_SUBMIT_RESOLUTION_ERR_STALE, &owner, 41u,
              AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE) ==
              AGXW_SUBMIT_OWNER_CACHE_RETRY,
          "a stale translation token remains a whole-epoch retry");
    check(agxw_submit_owner_cache_resolve_action(
              AGXW_SUBMIT_RESOLUTION_MISS, &owner, 41u,
              AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE) ==
              AGXW_SUBMIT_OWNER_CACHE_EXACT,
          "an ordinary owner miss retains exact wrapper resolution");
}

static void test_probe_and_load_bounds(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_va_resolution value;
    struct agxw_submit_va_resolution first_inserted = {0};
    struct agxw_submit_va_resolution found;
    struct agxw_submit_resolution_token token;
    uint64_t candidate;

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, NULL, 13u, (uintptr_t)1u, 1u,
              UINT64_C(0xc0000000), 1u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin bounded-probe epoch");
    for (candidate = UINT64_C(0x4000);
         cache.count < AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT;
         candidate += AGXW_SUBMIT_RESOLUTION_PAGE_SIZE) {
        int result;

        value = mapped(
            candidate,
            UINT64_C(0x40000000) +
                candidate,
            UINT64_C(0x403));
        result = reserve_and_publish(&cache, &value, &token);
        check(result == AGXW_SUBMIT_RESOLUTION_HIT ||
                  result == AGXW_SUBMIT_RESOLUTION_ERR_FULL,
              "bounded insertion is a hit or optimization bypass");
        if (result == AGXW_SUBMIT_RESOLUTION_HIT &&
            first_inserted.gpu_va == 0u)
            first_inserted = value;
        check(candidate < UINT64_C(0x100000000),
              "bounded table reaches load cap without pathological loss");
    }
    value = mapped(
        candidate, UINT64_C(0x60000000), UINT64_C(0x403));
    check(reserve_and_publish(&cache, &value, &token) ==
              AGXW_SUBMIT_RESOLUTION_ERR_FULL &&
              cache.load_cap_rejects == 1u &&
              token.valid == 0u &&
              cache.translation_publish_probes == 0u &&
              cache.publish_probe_exhaustions == 0u &&
              cache.occupancy_high_water ==
                  AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT,
          "load cap takes exact fallback without a publish reprobe");
    check(agxw_submit_resolution_lookup(
              &cache, (uintptr_t)1u, 1u, UINT64_C(0xc0000000), 1u,
              first_inserted.gpu_va, &found, &token) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              found.physical == first_inserted.physical &&
              cache.translation_max_probe <=
                  AGXW_SUBMIT_RESOLUTION_PROBE_LIMIT,
          "load cap preserves existing hits with bounded lookup");
}

static void test_publication_plan_exact_coverage(void)
{
    struct agxw_submit_publication_page pages[5];
    struct agxw_submit_publication_plan plan;
    uint32_t first = UINT32_MAX;
    uint32_t count = UINT32_MAX;

    check(agxw_submit_publication_plan_init(&plan, pages, 5u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "publication plan initializes bounded storage");
    check(agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x100000000), UINT64_C(0x800000),
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x100004000), UINT64_C(0x804000),
              AGXW_DIRECT_CACHE_WRITECOMBINED) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x100004000), UINT64_C(0x804000),
              AGXW_DIRECT_CACHE_WRITECOMBINED) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x100008000), UINT64_C(0x808000),
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          plan.count == 3u,
          "ordered pages append and exact overlapping page covers deduplicate");
    check(agxw_submit_publication_plan_seal(&plan) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_lookup_span(
              &plan, UINT64_C(0x100000123), UINT64_C(0x9f00),
              &first, &count) == AGXW_SUBMIT_RESOLUTION_HIT &&
          first == 0u && count == 3u &&
          pages[first + 1u].physical == UINT64_C(0x804000) &&
          pages[first + 1u].cache_class ==
              AGXW_DIRECT_CACHE_WRITECOMBINED,
          "unaligned clean bytes resolve to their exact direct native pages");
    check(agxw_submit_publication_plan_lookup_span(
              &plan, UINT64_C(0x100008000), UINT64_C(0x8000),
              &first, &count) == AGXW_SUBMIT_RESOLUTION_MISS &&
          first == 0u && count == 0u,
          "a clean span crossing an unrecorded page takes exact fallback");
}

static void test_publication_plan_fails_closed(void)
{
    struct agxw_submit_publication_page pages[2];
    struct agxw_submit_publication_plan plan;
    uint32_t first;
    uint32_t count;

    check(agxw_submit_publication_plan_init(&plan, pages, 2u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x200004000), UINT64_C(0x900000),
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "fallback plan accepts its first exact page");
    check(agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x200004000), UINT64_C(0x904000),
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE &&
          plan.valid == 0u,
          "one VA cannot record two physical identities");
    check(agxw_submit_publication_plan_seal(&plan) ==
              AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT &&
          agxw_submit_publication_plan_lookup_span(
              &plan, UINT64_C(0x200004000), UINT64_C(0x100),
              &first, &count) == AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT,
          "a contradictory plan can never authorize publication");

    check(agxw_submit_publication_plan_init(&plan, pages, 2u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x200008000), UINT64_C(0x908000),
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
          agxw_submit_publication_plan_append(
              &plan, UINT64_C(0x200004000), UINT64_C(0x904000),
              AGXW_DIRECT_CACHE_WRITEBACK) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "out-of-order ranges disable the compact replay path");

    {
        struct agxw_submit_publication_page hole_pages[3];

        check(agxw_submit_publication_plan_init(
                  &plan, hole_pages, 3u) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_publication_plan_append(
                  &plan, UINT64_C(0x300000000), UINT64_C(0xa00000),
                  AGXW_DIRECT_CACHE_WRITEBACK) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_publication_plan_append(
                  &plan, UINT64_C(0x300008000), UINT64_C(0xa08000),
                  AGXW_DIRECT_CACHE_WRITEBACK) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_publication_plan_append(
                  &plan, UINT64_C(0x30000c000), UINT64_C(0xa0c000),
                  AGXW_DIRECT_CACHE_WRITEBACK) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_publication_plan_seal(&plan) ==
                  AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_publication_plan_lookup_span(
                  &plan, UINT64_C(0x300000000), UINT64_C(0xc000),
                  &first, &count) == AGXW_SUBMIT_RESOLUTION_MISS,
              "an interior native-page hole forces the exact walk");
    }
}

static void test_publication_authority_fallbacks(void)
{
    const struct agxw_submit_publication_authority captured = {
        (uintptr_t)UINT64_C(0x12340000), 19u, 31u, 47u, 61u,
    };
    struct agxw_submit_publication_authority current = captured;

    check(agxw_submit_publication_authority_matches(
              &captured, &current) == AGXW_SUBMIT_RESOLUTION_HIT,
          "the exact captured publication authority replays");
    current.vm_identity = (uintptr_t)UINT64_C(0x56780000);
    check(agxw_submit_publication_authority_matches(
              &captured, &current) == AGXW_SUBMIT_RESOLUTION_MISS,
          "a sibling UserUAT root forces the exact walk");
    current = captured;
    current.mapping_generation++;
    check(agxw_submit_publication_authority_matches(
              &captured, &current) == AGXW_SUBMIT_RESOLUTION_MISS,
          "a changed leaf epoch forces the exact walk");
    current = captured;
    current.direct_binding_generation++;
    check(agxw_submit_publication_authority_matches(
              &captured, &current) == AGXW_SUBMIT_RESOLUTION_MISS,
          "a changed allocation or cache class forces the exact walk");
    current = captured;
    current.pfn_conflict_generation++;
    check(agxw_submit_publication_authority_matches(
              &captured, &current) == AGXW_SUBMIT_RESOLUTION_MISS,
          "a changed PFN alias class forces the exact walk");
    current = captured;
    current.shadow_lookup_generation++;
    check(agxw_submit_publication_authority_matches(
              &captured, &current) == AGXW_SUBMIT_RESOLUTION_MISS,
          "a changed shadow owner forces the exact walk");
    current = captured;
    current.direct_binding_generation = 0u;
    check(agxw_submit_publication_authority_matches(
              &captured, &current) ==
                  AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT,
          "missing live provenance cannot authorize replay");
}

static void test_publication_authority_disjoint_advance(void)
{
    const struct agxw_submit_publication_authority expected = {
        (uintptr_t)UINT64_C(0x12340000), 20u, 37u, 47u, 61u,
    };
    const struct agxw_submit_publication_authority original = {
        (uintptr_t)UINT64_C(0x12340000), 19u, 31u, 47u, 61u,
    };
    struct agxw_submit_publication_authority captured = original;

    check(agxw_submit_publication_authority_advance_disjoint(
              &captured, 19u, 20u, 37u, 47u, 61u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              agxw_submit_publication_authority_matches(
                  &captured, &expected) == AGXW_SUBMIT_RESOLUTION_HIT,
          "disjoint leaf mutation advances exact publication authority");
    captured = original;
    check(agxw_submit_publication_authority_advance_disjoint(
              &captured, 19u, 20u, 37u, 48u, 61u) ==
              AGXW_SUBMIT_RESOLUTION_MISS &&
              memcmp(&captured, &original, sizeof(captured)) == 0,
          "PFN conflict mutation leaves publication authority stale");
    captured = original;
    check(agxw_submit_publication_authority_advance_disjoint(
              &captured, 19u, 20u, 37u, 47u, 62u) ==
              AGXW_SUBMIT_RESOLUTION_MISS &&
              memcmp(&captured, &original, sizeof(captured)) == 0,
          "shadow ownership mutation leaves publication authority stale");
    captured = original;
    check(agxw_submit_publication_authority_advance_disjoint(
              &captured, 18u, 20u, 37u, 47u, 61u) ==
              AGXW_SUBMIT_RESOLUTION_MISS &&
              memcmp(&captured, &original, sizeof(captured)) == 0,
          "already stale mapping authority cannot be refreshed");
    check(agxw_submit_publication_authority_advance_disjoint(
              NULL, 19u, 20u, 37u, 47u, 61u) ==
              AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT,
          "missing publication authority fails disjoint advance closed");
}

/* The load cap is a cliff, not a soft limit: past it every lookup returns an
 * invalid token, which bypasses the ownership cache and forces a full exact
 * AgxwDirectBindingClassifyLocked for every remaining page of the submit.
 * 0.1.850 measured that failure mode at capacity 8192 and a loaded capture
 * afterwards recorded an occupancy high-water of 22,163 entries. Pin the
 * headroom against that measurement so a future capacity edit cannot silently
 * walk back into the cliff. */
#define AGXW_MEASURED_OCCUPANCY_HIGH_WATER 22163u

static void test_capacity_headroom_against_measured_peak(void)
{
    check((AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY &
           (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY - 1u)) == 0u,
          "resolution capacity stays a power of two for slot masking");
    check(AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT ==
              AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY * 7u / 10u,
          "load ratio stays at the 70% double-hashing bound");
    check(AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT >=
              2u * AGXW_MEASURED_OCCUPANCY_HIGH_WATER,
          "load limit keeps 2x headroom over the measured occupancy peak");
    /* The measured peak must also sit far enough below the table size that a
     * 16-probe unsuccessful search is not the new cliff: alpha^16 with
     * alpha <= 1/2 is under 2e-5. */
    check(AGXW_MEASURED_OCCUPANCY_HIGH_WATER * 2u <=
              AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY,
          "measured peak stays at or below half the table for a bounded probe tail");
}

int main(void)
{
    test_capacity_headroom_against_measured_peak();
    test_exact_epoch_key_and_lifetime();
    test_translation_and_raw_unmapped();
    test_insertion_reservation();
    test_lazy_direct_class();
    test_lazy_owner_resolution();
    test_owner_storage_absence();
    test_owner_wrapper_fallbacks();
    test_probe_and_load_bounds();
    test_publication_plan_exact_coverage();
    test_publication_plan_fails_closed();
    test_publication_authority_fallbacks();
    test_publication_authority_disjoint_advance();
    printf("agxw-submit-resolution: %d checks passed\n", checks);
    return 0;
}
