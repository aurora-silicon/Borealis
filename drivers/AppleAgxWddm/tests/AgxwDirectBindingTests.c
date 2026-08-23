/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_direct_binding.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-direct-binding: FAIL: %s\n", what);
        exit(1);
    }
}

static struct agxw_direct_binding_key key(
    uintptr_t process, uint64_t generation, uint64_t va)
{
    struct agxw_direct_binding_key value;

    value.process_cookie = process;
    value.process_generation = generation;
    value.gpu_va = va;
    return value;
}

static void test_publish_lookup_remove(void)
{
    struct agxw_direct_binding_entry bindings[16];
    struct agxw_direct_pfn_entry pfns[64];
    struct agxw_direct_binding_registry registry;
    struct agxw_direct_binding_key first =
        key((uintptr_t)0x1000u, 7u, UINT64_C(0x100000000));
    enum agxw_direct_cache_class cache = AGXW_DIRECT_CACHE_UNKNOWN;
    uint64_t binding_generation = 0u;
    uintptr_t allocation = 0u;
    uint64_t allocation_generation = 0u;

    check(agxw_direct_binding_registry_init(
              &registry, bindings, 16u, pfns, 64u) ==
              AGXW_DIRECT_BINDING_OK,
          "registry accepts power-of-two exact indices");
    check(agxw_direct_binding_registry_publish(
              &registry, &first, (uintptr_t)0x2000u, 11u,
              UINT64_C(0x400000), AGXW_DIRECT_CACHE_WRITEBACK,
              &binding_generation) == AGXW_DIRECT_BINDING_OK &&
              binding_generation != 0u && registry.binding_live == 1u &&
              registry.pfn_live == 4u,
          "publish cross-indexes one native binding as four exact PFNs");
    check(agxw_direct_binding_registry_lookup(
              &registry, &first, UINT64_C(0x400000), &cache,
              &binding_generation, &allocation,
              &allocation_generation) == AGXW_DIRECT_BINDING_OK &&
              cache == AGXW_DIRECT_CACHE_WRITEBACK &&
              binding_generation != 0u && allocation == (uintptr_t)0x2000u &&
              allocation_generation == 11u,
          "lookup validates process, allocation, binding and physical identity");
    check(agxw_direct_binding_registry_lookup(
              &registry, &first, UINT64_C(0x404000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_STALE &&
              cache == AGXW_DIRECT_CACHE_UNKNOWN,
          "physical remap mismatch fails closed");
    check(agxw_direct_binding_registry_remove(&registry, &first) ==
              AGXW_DIRECT_BINDING_OK && registry.binding_live == 0u &&
              registry.pfn_live == 0u,
          "remove retires binding and all four PFN references");
    check(agxw_direct_binding_registry_lookup(
              &registry, &first, UINT64_C(0x400000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_NOT_FOUND,
          "removed binding cannot be reused by a later submit");
}

static void test_conflicting_cache_alias(void)
{
    struct agxw_direct_binding_entry bindings[16];
    struct agxw_direct_pfn_entry pfns[64];
    struct agxw_direct_binding_registry registry;
    struct agxw_direct_binding_key wb =
        key((uintptr_t)0x1000u, 1u, UINT64_C(0x100000000));
    struct agxw_direct_binding_key wc =
        key((uintptr_t)0x3000u, 2u, UINT64_C(0x200000000));
    enum agxw_direct_cache_class cache;

    check(agxw_direct_binding_registry_init(
              &registry, bindings, 16u, pfns, 64u) ==
              AGXW_DIRECT_BINDING_OK,
          "conflict registry initializes");
    check(agxw_direct_binding_registry_publish(
              &registry, &wb, (uintptr_t)0x2000u, 1u,
              UINT64_C(0x800000), AGXW_DIRECT_CACHE_WRITEBACK,
              NULL) == AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &wc, (uintptr_t)0x4000u, 1u,
              UINT64_C(0x800000), AGXW_DIRECT_CACHE_WRITECOMBINED,
              NULL) == AGXW_DIRECT_BINDING_OK,
          "registry records both aliases instead of hiding a conflict");
    check(agxw_direct_binding_registry_lookup(
              &registry, &wb, UINT64_C(0x800000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_CONFLICT,
          "WB lookup refuses a PFN also owned as WC");
    check(agxw_direct_binding_registry_lookup(
              &registry, &wc, UINT64_C(0x800000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_CONFLICT,
          "WC lookup refuses a PFN also owned as WB");
    check(agxw_direct_binding_registry_remove(&registry, &wb) ==
              AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_lookup(
              &registry, &wc, UINT64_C(0x800000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_OK &&
              cache == AGXW_DIRECT_CACHE_WRITECOMBINED,
          "removing the conflicting owner restores exact WC provenance");
}

static void test_generation_and_owner_invalidation(void)
{
    struct agxw_direct_binding_entry bindings[32];
    struct agxw_direct_pfn_entry pfns[128];
    struct agxw_direct_binding_registry registry;
    struct agxw_direct_binding_key old_process =
        key((uintptr_t)0x1000u, 1u, UINT64_C(0x100000000));
    struct agxw_direct_binding_key new_process =
        key((uintptr_t)0x1000u, 2u, UINT64_C(0x100000000));
    struct agxw_direct_binding_key second =
        key((uintptr_t)0x1000u, 1u, UINT64_C(0x100004000));
    enum agxw_direct_cache_class cache;

    check(agxw_direct_binding_registry_init(
              &registry, bindings, 32u, pfns, 128u) ==
              AGXW_DIRECT_BINDING_OK,
          "generation registry initializes");
    check(agxw_direct_binding_registry_publish(
              &registry, &old_process, (uintptr_t)0x2000u, 5u,
              UINT64_C(0x1000000), AGXW_DIRECT_CACHE_WRITECOMBINED,
              NULL) == AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &second, (uintptr_t)0x2000u, 5u,
              UINT64_C(0x1040000), AGXW_DIRECT_CACHE_WRITECOMBINED,
              NULL) == AGXW_DIRECT_BINDING_OK,
          "two allocation bindings publish");
    check(agxw_direct_binding_registry_lookup(
              &registry, &new_process, UINT64_C(0x1000000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_NOT_FOUND,
          "reused process cookie cannot cross a process generation");
    check(agxw_direct_binding_registry_remove_allocation(
              &registry, (uintptr_t)0x2000u, 5u) == 2u &&
              registry.binding_live == 0u && registry.pfn_live == 0u,
          "allocation destruction invalidates every exact VA binding");
}

static void test_rebind_and_rehash(void)
{
    struct agxw_direct_binding_entry bindings[16];
    struct agxw_direct_pfn_entry pfns[64];
    struct agxw_direct_binding_entry grown_bindings[32];
    struct agxw_direct_pfn_entry grown_pfns[128];
    struct agxw_direct_binding_registry registry;
    struct agxw_direct_binding_registry grown;
    struct agxw_direct_binding_key binding =
        key((uintptr_t)0x1000u, 3u, UINT64_C(0x100000000));
    enum agxw_direct_cache_class cache;
    uint64_t first_generation;
    uint64_t second_generation;
    uint64_t rehashed_generation;

    check(agxw_direct_binding_registry_init(
              &registry, bindings, 16u, pfns, 64u) ==
              AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &binding, (uintptr_t)0x2000u, 8u,
              UINT64_C(0x2000000), AGXW_DIRECT_CACHE_WRITEBACK,
              &first_generation) == AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &binding, (uintptr_t)0x2000u, 8u,
              UINT64_C(0x2040000), AGXW_DIRECT_CACHE_WRITECOMBINED,
              &second_generation) == AGXW_DIRECT_BINDING_OK &&
              second_generation > first_generation &&
              registry.binding_live == 1u && registry.pfn_live == 4u,
          "rebind atomically replaces physical and cache identity");
    check(agxw_direct_binding_registry_lookup(
              &registry, &binding, UINT64_C(0x2000000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_STALE &&
          agxw_direct_binding_registry_lookup(
              &registry, &binding, UINT64_C(0x2040000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_OK &&
              cache == AGXW_DIRECT_CACHE_WRITECOMBINED,
          "only the new binding generation is authoritative");
    check(agxw_direct_binding_registry_init(
              &grown, grown_bindings, 32u, grown_pfns, 128u) ==
              AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_rehash(&grown, &registry) ==
              AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_lookup(
              &grown, &binding, UINT64_C(0x2040000), &cache,
              &rehashed_generation, NULL, NULL) ==
              AGXW_DIRECT_BINDING_OK &&
              rehashed_generation == second_generation,
          "growth preserves both indices and binding generation");
}

static void test_same_class_alias_lifetime(void)
{
    struct agxw_direct_binding_entry bindings[16];
    struct agxw_direct_pfn_entry pfns[64];
    struct agxw_direct_binding_registry registry;
    struct agxw_direct_binding_key first =
        key((uintptr_t)0x1000u, 1u, UINT64_C(0x100000000));
    struct agxw_direct_binding_key second =
        key((uintptr_t)0x3000u, 2u, UINT64_C(0x200000000));
    enum agxw_direct_cache_class cache;

    check(agxw_direct_binding_registry_init(
              &registry, bindings, 16u, pfns, 64u) ==
              AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &first, (uintptr_t)0x2000u, 1u,
              UINT64_C(0x800000), AGXW_DIRECT_CACHE_WRITECOMBINED,
              NULL) == AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &second, (uintptr_t)0x4000u, 1u,
              UINT64_C(0x800000), AGXW_DIRECT_CACHE_WRITECOMBINED,
              NULL) == AGXW_DIRECT_BINDING_OK &&
              registry.pfn_live == 4u,
          "same-class shared aliases use one four-PFN identity");
    check(agxw_direct_binding_registry_remove(&registry, &first) ==
              AGXW_DIRECT_BINDING_OK && registry.pfn_live == 4u &&
          agxw_direct_binding_registry_lookup(
              &registry, &second, UINT64_C(0x800000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_OK &&
              cache == AGXW_DIRECT_CACHE_WRITECOMBINED,
          "one shared owner cannot retire another owner's PFN identity");
    check(agxw_direct_binding_registry_remove_process(
              &registry, (uintptr_t)0x3000u, 1u) == 0u &&
          agxw_direct_binding_registry_remove_process(
              &registry, (uintptr_t)0x3000u, 2u) == 1u &&
              registry.binding_live == 0u && registry.pfn_live == 0u,
          "process removal requires the exact process generation");
}

static void test_stale_index_and_saturated_publish(void)
{
    struct agxw_direct_binding_entry bindings[16];
    struct agxw_direct_pfn_entry pfns[64];
    struct agxw_direct_binding_registry registry;
    struct agxw_direct_binding_key first =
        key((uintptr_t)0x1000u, 1u, UINT64_C(0x100000000));
    struct agxw_direct_binding_key second =
        key((uintptr_t)0x3000u, 1u, UINT64_C(0x200000000));
    enum agxw_direct_cache_class cache;
    uint32_t slot;

    check(agxw_direct_binding_registry_init(
              &registry, bindings, 16u, pfns, 64u) ==
              AGXW_DIRECT_BINDING_OK &&
          agxw_direct_binding_registry_publish(
              &registry, &first, (uintptr_t)0x2000u, 1u,
              UINT64_C(0xc00000), AGXW_DIRECT_CACHE_WRITEBACK,
              NULL) == AGXW_DIRECT_BINDING_OK,
          "stale-index registry publishes a baseline binding");
    for (slot = 0u; slot < registry.pfn_capacity; slot++) {
        if (registry.pfns[slot].state == 1u) {
            registry.pfns[slot].writeback_refs = UINT32_MAX;
            break;
        }
    }
    check(agxw_direct_binding_registry_publish(
              &registry, &second, (uintptr_t)0x4000u, 1u,
              UINT64_C(0xc00000), AGXW_DIRECT_CACHE_WRITEBACK,
              NULL) == AGXW_DIRECT_BINDING_FULL &&
              registry.binding_live == 1u,
          "saturated PFN refcount rejects a publish before either index mutates");
    registry.pfns[slot].writeback_refs = 0u;
    check(agxw_direct_binding_registry_lookup(
              &registry, &first, UINT64_C(0xc00000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_STALE &&
              cache == AGXW_DIRECT_CACHE_UNKNOWN,
          "corrupted PFN cross-index fails closed");
}

int main(void)
{
    test_publish_lookup_remove();
    test_conflicting_cache_alias();
    test_generation_and_owner_invalidation();
    test_rebind_and_rehash();
    test_same_class_alias_lifetime();
    test_stale_index_and_saturated_publish();
    printf("agxw-direct-binding: PASS (%d checks)\n", g_checks);
    return 0;
}
