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
              &cache, &storage, 7u, vm, 11u, ttbat, 3u) ==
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
              &cache, &storage, 8u, vm, 11u, ttbat, 3u) ==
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
              &cache, &storage, 9u, vm, 21u, ttbat, 7u) ==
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
              &cache, &storage, 31u, vm, 17u, ttbat, 5u) ==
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
              &cache, &storage, 32u, vm, 17u, ttbat, 5u) ==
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
              &cache, &storage, 10u, vm, 22u, ttbat, 2u) ==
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
              &cache, &storage, 13u, (uintptr_t)1u, 1u,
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

int main(void)
{
    test_exact_epoch_key_and_lifetime();
    test_translation_and_raw_unmapped();
    test_insertion_reservation();
    test_lazy_direct_class();
    test_probe_and_load_bounds();
    printf("agxw-submit-resolution: %d checks passed\n", checks);
    return 0;
}
