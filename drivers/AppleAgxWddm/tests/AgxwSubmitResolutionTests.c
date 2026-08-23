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

static void test_epoch(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_owner_resolution owner = {0};
    const uintptr_t vm = (uintptr_t)UINT64_C(0x12340000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, 7u, vm, 11u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin exact nonzero epoch");
    owner.physical = UINT64_C(0x8000);
    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "publish owner in exact epoch");
    memset(&owner, 0, sizeof(owner));
    check(agxw_submit_resolution_owner_lookup(
              &cache, vm, 12u, UINT64_C(0x8000), &owner) ==
              AGXW_SUBMIT_RESOLUTION_ERR_STALE,
          "mapping generation change fails closed");
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, 8u, vm, 12u) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              cache.owner_count == 0u &&
              agxw_submit_resolution_owner_lookup(
                  &cache, vm, 12u, UINT64_C(0x8000), &owner) ==
                  AGXW_SUBMIT_RESOLUTION_MISS,
          "new submit stamp cannot inherit old ownership");
}

static void test_owner_results(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_owner_resolution owner = {0};
    const uintptr_t vm = (uintptr_t)UINT64_C(0x45670000);

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, 9u, vm, 21u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin owner epoch");
    owner.physical = UINT64_C(0x10000);
    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "publish authoritative direct miss");
    memset(&owner, 0, sizeof(owner));
    check(agxw_submit_resolution_owner_lookup(
              &cache, vm, 21u, UINT64_C(0x10000), &owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              owner.kind == AGXW_SUBMIT_OWNER_DIRECT,
          "direct ownership result is reusable in locked epoch");

    memset(&owner, 0, sizeof(owner));
    owner.physical = UINT64_C(0x14000);
    owner.allocation_identity = (uintptr_t)UINT64_C(0xabcdef00);
    owner.record_identity = (uintptr_t)UINT64_C(0x12345600);
    owner.page_index = 17u;
    owner.generation = 31u;
    owner.kind = AGXW_SUBMIT_OWNER_SHADOW;
    check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "publish generation-qualified shadow owner");
    memset(&owner, 0, sizeof(owner));
    check(agxw_submit_resolution_owner_lookup(
              &cache, vm, 21u, UINT64_C(0x14000), &owner) ==
              AGXW_SUBMIT_RESOLUTION_HIT &&
              owner.allocation_identity ==
                  (uintptr_t)UINT64_C(0xabcdef00) &&
              owner.record_identity ==
                  (uintptr_t)UINT64_C(0x12345600) &&
              owner.page_index == 17u && owner.generation == 31u,
          "shadow owner identity is byte exact");
    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
              AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT,
          "direct result cannot carry stale shadow identity");
}

static void test_capacity_is_optional(void)
{
    static struct agxw_submit_resolution_storage storage;
    struct agxw_submit_resolution_cache cache = {0};
    struct agxw_submit_owner_resolution owner = {0};
    uint32_t index;

    agxw_submit_resolution_storage_reset(&storage);
    check(agxw_submit_resolution_cache_begin(
              &cache, &storage, 13u, (uintptr_t)1u, 1u) ==
              AGXW_SUBMIT_RESOLUTION_HIT,
          "begin capacity epoch");
    for (index = 0u; index < AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY; index++) {
        owner.physical = ((uint64_t)index + 1u) << 14;
        owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
        check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
                  AGXW_SUBMIT_RESOLUTION_HIT,
              "fill bounded ownership table");
    }
    owner.physical = UINT64_C(0x900000000);
    check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
              AGXW_SUBMIT_RESOLUTION_ERR_FULL,
          "full table asks caller to use uncached path");
    check(cache.owner_count == AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY &&
              agxw_submit_resolution_owner_lookup(
                  &cache, (uintptr_t)1u, 1u, UINT64_C(0x4000), &owner) ==
                  AGXW_SUBMIT_RESOLUTION_MISS,
          "saturated table bypasses further lookup probe chains");
    owner.physical = UINT64_C(0x900000000);
    owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
    check(agxw_submit_resolution_owner_publish(&cache, &owner) ==
              AGXW_SUBMIT_RESOLUTION_ERR_FULL,
          "saturated table bypasses further publication probe chains");
}

int main(void)
{
    test_epoch();
    test_owner_results();
    test_capacity_is_optional();
    printf("agxw-submit-resolution: %d checks passed\n", checks);
    return 0;
}
