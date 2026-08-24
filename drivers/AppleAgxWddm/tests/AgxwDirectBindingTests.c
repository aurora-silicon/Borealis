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
    uint64_t physical = 0u;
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
              registry.pfn_live == 1u,
          "publish cross-indexes one native binding as one exact native page");
    check(agxw_direct_binding_registry_lookup_key(
              &registry, &first, &physical, &cache,
              &binding_generation, &allocation,
              &allocation_generation) == AGXW_DIRECT_BINDING_OK &&
              physical == UINT64_C(0x400000) &&
              cache == AGXW_DIRECT_CACHE_WRITEBACK &&
              binding_generation != 0u &&
              allocation == (uintptr_t)0x2000u &&
              allocation_generation == 11u,
          "key lookup returns the exact cross-indexed physical and owner identity");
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
          "remove retires binding and its native-page reference");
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
    check(agxw_direct_binding_registry_pfn_conflicts(
              &registry, UINT64_C(0x800000),
              AGXW_DIRECT_CACHE_WRITEBACK) == 1 &&
          agxw_direct_binding_registry_key_conflicts(
              &registry, &wc) == 1,
          "conflict queries expose cross-process cache-class invalidation");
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
              registry.binding_live == 1u && registry.pfn_live == 1u,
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
              registry.pfn_live == 1u,
          "same-class shared aliases use one native-page identity");
    check(agxw_direct_binding_registry_remove(&registry, &first) ==
              AGXW_DIRECT_BINDING_OK && registry.pfn_live == 1u &&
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
    {
        uint64_t physical = UINT64_MAX;

        check(agxw_direct_binding_registry_lookup_key(
                  &registry, &first, &physical, &cache,
                  NULL, NULL, NULL) == AGXW_DIRECT_BINDING_STALE &&
                  physical == 0u && cache == AGXW_DIRECT_CACHE_UNKNOWN,
              "key lookup with a corrupt PFN index returns no physical authority");
    }
    check(agxw_direct_binding_registry_lookup(
              &registry, &first, UINT64_C(0xc00000), &cache,
              NULL, NULL, NULL) == AGXW_DIRECT_BINDING_STALE &&
              cache == AGXW_DIRECT_CACHE_UNKNOWN,
          "corrupted PFN cross-index fails closed");
}

static void test_wc_certificate_authority(void)
{
    const struct agxw_wc_binding_certificate_key original = {
        .vm_identity = (uintptr_t)0x1000u,
        .mapping_generation = 17u,
        .process_cookie = (uintptr_t)0x2000u,
        .process_generation = 23u,
        .binding_mutation_generation = 31u,
        .pfn_conflict_generation = 37u,
        .vm_id = 3u,
    };
    struct agxw_wc_binding_certificate_key changed = original;
    enum agxw_wc_binding_certificate_match reason;

    check(agxw_wc_binding_certificate_key_match(
              &original, &original, &reason) ==
              AGXW_WC_CERTIFICATE_MATCH &&
          reason == AGXW_WC_CERTIFICATE_MATCH,
          "certificate reuses only an exact VM, process and binding epoch");
    check(agxw_wc_binding_certificate_key_match(
              NULL, &original, &reason) == AGXW_WC_CERTIFICATE_COLD &&
          reason == AGXW_WC_CERTIFICATE_COLD,
          "missing page certificate takes the exact walk");

    changed.mapping_generation++;
    check(agxw_wc_binding_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_WC_CERTIFICATE_UAT_CHANGED,
          "leaf or permission mutation invalidates the certificate");
    changed = original;
    changed.process_generation++;
    check(agxw_wc_binding_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_WC_CERTIFICATE_PROCESS_CHANGED,
          "recycled process identity invalidates the certificate");
    changed = original;
    changed.binding_mutation_generation++;
    check(agxw_wc_binding_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_WC_CERTIFICATE_BINDING_CHANGED,
          "PFN, cache class, or allocation lifetime mutation invalidates the certificate");
    changed = original;
    changed.pfn_conflict_generation++;
    check(agxw_wc_binding_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_WC_CERTIFICATE_BINDING_CHANGED,
          "an opposite-class alias invalidates every affected WC certificate");

    check(agxw_wc_binding_certificate_pages_eligible(
              260u, 260u, 0u, 0u, 0u, 260u),
          "an entirely direct WC clean range is certifiable");
    check(!agxw_wc_binding_certificate_pages_eligible(
              260u, 259u, 1u, 0u, 0u, 259u) &&
          !agxw_wc_binding_certificate_pages_eligible(
              260u, 260u, 0u, 0u, 1u, 259u) &&
          !agxw_wc_binding_certificate_pages_eligible(
              260u, 259u, 0u, 1u, 0u, 259u),
          "shadow, WB, and unmapped pages retain the exact walk");
}

static void test_wc_page_certificate_cache(void)
{
    struct agxw_wc_page_certificate_entry entries[8];
    struct agxw_wc_page_certificate_table table;
    uint64_t physical = 0u;
    uint64_t last_va = 0u;
    uint64_t last_physical = 0u;
    uint32_t index;
    int inserted;

    check(agxw_wc_page_certificate_table_init(
              &table, entries, 8u) == AGXW_DIRECT_BINDING_OK,
          "page certificate accepts a four-way power-of-two table");
    check(agxw_wc_page_certificate_publish(
              &table, UINT64_C(0x100000000), UINT64_C(0x800000),
              &inserted) == AGXW_DIRECT_BINDING_OK && inserted == 1 &&
          agxw_wc_page_certificate_lookup(
              &table, UINT64_C(0x100000000), &physical) ==
              AGXW_DIRECT_BINDING_OK && physical == UINT64_C(0x800000),
          "page certificate returns the exact physical page it proved");
    check(agxw_wc_page_certificate_publish(
              &table, UINT64_C(0x100000000), UINT64_C(0x800000),
              &inserted) == AGXW_DIRECT_BINDING_OK && inserted == 0,
          "republishing an unchanged page only refreshes recency");
    check(agxw_wc_page_certificate_publish(
              &table, UINT64_C(0x100000000), UINT64_C(0x804000),
              &inserted) == AGXW_DIRECT_BINDING_STALE,
          "one topology epoch cannot certify two physical identities for a VA");

    for (index = 0u; index < 64u; index++) {
        last_va = UINT64_C(0x200000000) +
                  (uint64_t)index * AGXW_DIRECT_BINDING_PAGE_SIZE;
        last_physical = UINT64_C(0x1000000) +
                        (uint64_t)index * AGXW_DIRECT_BINDING_PAGE_SIZE;
        check(agxw_wc_page_certificate_publish(
                  &table, last_va, last_physical, &inserted) ==
                  AGXW_DIRECT_BINDING_OK,
              "bounded page cache replaces only an old same-set entry");
    }
    check(table.live <= table.capacity &&
          agxw_wc_page_certificate_lookup(
              &table, last_va, &physical) == AGXW_DIRECT_BINDING_OK &&
          physical == last_physical,
          "the newest page survives bounded set-associative replacement");
    agxw_wc_page_certificate_table_reset(&table);
    check(table.live == 0u &&
          agxw_wc_page_certificate_lookup(
              &table, last_va, &physical) ==
              AGXW_DIRECT_BINDING_NOT_FOUND,
          "topology invalidation removes every cached page");
}

static void test_read_range_certificate_authority(void)
{
    const struct agxw_read_range_certificate_key original = {
        .binding = {
            .vm_identity = (uintptr_t)0x1000u,
            .mapping_generation = 17u,
            .process_cookie = (uintptr_t)0x2000u,
            .process_generation = 23u,
            .binding_mutation_generation = 31u,
            .pfn_conflict_generation = 37u,
            .vm_id = 3u,
        },
        .ttbat_physical = UINT64_C(0x300000),
        .root_physical_address = UINT64_C(0x400000),
        .shadow_lookup_generation = 0u,
    };
    struct agxw_read_range_certificate_key changed = original;
    enum agxw_read_range_certificate_match reason;

    check(agxw_read_range_certificate_key_match(
              NULL, &original, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_COLD &&
              reason == AGXW_READ_RANGE_CERTIFICATE_COLD,
          "an absent read-range certificate is a cold miss");
    check(agxw_read_range_certificate_key_match(
              &original, &original, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_MATCH,
          "zero shadow generation is a legal exact authority");
    changed.binding.mapping_generation++;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED,
          "a PTE mutation retires every certified range");
    changed = original;
    changed.binding.process_generation++;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_PROCESS_CHANGED,
          "a recycled process identity retires every certified range");
    changed = original;
    changed.binding.binding_mutation_generation++;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_BINDING_CHANGED,
          "a binding lifetime mutation retires every certified range");
    changed = original;
    changed.binding.pfn_conflict_generation++;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_BINDING_CHANGED,
          "an opposite-class alias retires every certified range");
    changed = original;
    changed.ttbat_physical += UINT64_C(0x4000);
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED,
          "a TTBAT replacement retires every certified range");
    changed = original;
    changed.root_physical_address += UINT64_C(0x4000);
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED,
          "a process-root replacement retires every certified range");
    changed = original;
    changed.ttbat_physical = 0u;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_INVALID,
          "an empty hardware-walk identity cannot authorize a range");
    changed = original;
    changed.shadow_lookup_generation++;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED &&
              reason == AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED,
          "a page becoming a shadow owner retires every certified range");
    changed = original;
    changed.binding.reserved = 1u;
    check(agxw_read_range_certificate_key_match(
              &original, &changed, &reason) ==
              AGXW_READ_RANGE_CERTIFICATE_INVALID,
          "reserved read-range certificate state fails closed");
}

static void test_read_range_certificate_cache(void)
{
    struct agxw_read_range_certificate_entry entries[8];
    struct agxw_read_range_certificate_table table;
    const uint64_t va = UINT64_C(0x100000000);
    const uint64_t length = UINT64_C(0x20000);
    const uint64_t pages =
        length / AGXW_DIRECT_BINDING_PAGE_SIZE;
    uint64_t found_pages = 0u;
    uint64_t last_va = 0u;
    uint32_t index;
    int inserted;

    check(agxw_read_range_certificate_table_init(
              &table, entries, 8u) == AGXW_DIRECT_BINDING_OK,
          "read-range certificate accepts a four-way power-of-two table");
    check(agxw_read_range_certificate_table_init(
              &table, entries, 12u) == AGXW_DIRECT_BINDING_INVALID,
          "a non-power-of-two bucket count is refused");
    check(agxw_read_range_certificate_table_init(
              &table, entries, 8u) == AGXW_DIRECT_BINDING_OK &&
          agxw_read_range_certificate_publish(
              &table, va, length, pages, &inserted) ==
              AGXW_DIRECT_BINDING_OK && inserted == 1 &&
          agxw_read_range_certificate_lookup(
              &table, va, length, &found_pages) ==
              AGXW_DIRECT_BINDING_OK && found_pages == pages,
          "a certified range replays its exact census page count");
    check(agxw_read_range_certificate_lookup(
              &table, va + UINT64_C(0x4000), UINT64_C(0x8000),
              &found_pages) == AGXW_DIRECT_BINDING_OK &&
          found_pages == 2u,
          "one certified interval proves a differently split subrange");
    check(agxw_read_range_certificate_lookup(
              &table, va + length - UINT64_C(0x4000),
              UINT64_C(0x8000), &found_pages) ==
              AGXW_DIRECT_BINDING_NOT_FOUND,
          "containment refuses a range crossing the certified end");
    check(agxw_read_range_certificate_lookup(
              &table, va + 1u, AGXW_DIRECT_BINDING_PAGE_SIZE,
              &found_pages) == AGXW_DIRECT_BINDING_INVALID &&
          agxw_read_range_certificate_lookup(
              &table, va, length + 1u, &found_pages) ==
              AGXW_DIRECT_BINDING_INVALID,
          "a certificate accepts only native-page intervals");
    check(agxw_read_range_certificate_publish(
              &table, va + UINT64_C(0x4000), UINT64_C(0x8000),
              2u, &inserted) ==
              AGXW_DIRECT_BINDING_OK && inserted == 0,
          "publishing a contained interval only refreshes its owner");
    check(agxw_read_range_certificate_publish(
              &table, va, length, pages + 1u, &inserted) ==
              AGXW_DIRECT_BINDING_INVALID,
          "the published census must match the native-page interval");
    check(agxw_read_range_certificate_publish(
              &table, va + length, UINT64_C(0x8000), 2u,
              &inserted) == AGXW_DIRECT_BINDING_OK && inserted == 1 &&
          table.live == 1u &&
          agxw_read_range_certificate_lookup(
              &table, va, length + UINT64_C(0x8000),
              &found_pages) == AGXW_DIRECT_BINDING_OK &&
          found_pages == pages + 2u,
          "adjacent certified intervals coalesce without a proof gap");
    check(agxw_read_range_certificate_publish(
              &table, va + UINT64_C(0x30000), UINT64_C(0x4000),
              1u, &inserted) == AGXW_DIRECT_BINDING_OK &&
          table.live == 2u &&
          agxw_read_range_certificate_publish(
              &table, va + UINT64_C(0x28000), UINT64_C(0x8000),
              2u, &inserted) == AGXW_DIRECT_BINDING_OK &&
          table.live == 1u &&
          agxw_read_range_certificate_lookup(
              &table, va, UINT64_C(0x34000), &found_pages) ==
              AGXW_DIRECT_BINDING_OK && found_pages == 13u,
          "a later proof bridges split intervals into one owner");
    check(agxw_read_range_certificate_publish(
              &table, va, length, 0u, &inserted) ==
              AGXW_DIRECT_BINDING_INVALID &&
          agxw_read_range_certificate_publish(
              &table, 0u, length, pages, &inserted) ==
              AGXW_DIRECT_BINDING_INVALID &&
          agxw_read_range_certificate_publish(
              &table, va, 0u, pages, &inserted) ==
              AGXW_DIRECT_BINDING_INVALID &&
          agxw_read_range_certificate_publish(
              &table, UINT64_MAX - UINT64_C(0x3fff),
              AGXW_DIRECT_BINDING_PAGE_SIZE, 1u, &inserted) ==
              AGXW_DIRECT_BINDING_INVALID,
          "empty, unaligned, and overflowing proofs are refused");

    for (index = 0u; index < 64u; index++) {
        last_va = UINT64_C(0x200000000) +
                  (uint64_t)index *
                      (AGXW_DIRECT_BINDING_PAGE_SIZE * 2u);
        check(agxw_read_range_certificate_publish(
                  &table, last_va, AGXW_DIRECT_BINDING_PAGE_SIZE,
                  1u, &inserted) ==
                  AGXW_DIRECT_BINDING_OK,
              "a full interval cache replaces its least-recently-used proof");
    }
    check(table.live <= table.capacity &&
          agxw_read_range_certificate_lookup(
              &table, last_va, AGXW_DIRECT_BINDING_PAGE_SIZE,
              &found_pages) == AGXW_DIRECT_BINDING_OK &&
          found_pages == 1u,
          "the newest range survives bounded interval replacement");
    agxw_read_range_certificate_table_reset(&table);
    check(table.live == 0u &&
          agxw_read_range_certificate_lookup(
              &table, last_va, length, &found_pages) ==
              AGXW_DIRECT_BINDING_NOT_FOUND,
          "authority invalidation removes every certified range");
}

/* Differential proof for the native-page cross-index.
 *
 * The index used to hold four entries per binding, one per 4-KiB subpage.
 * Collapsing them into one entry per 16-KiB native page is only sound because
 * binding physical addresses are 16-KiB aligned, so the subpage groups of two
 * different native pages are disjoint and their four counters always moved
 * together. This test states that as an executable invariant: a randomized
 * publish/rebind/remove workload is mirrored by a brute-force model that
 * decides CONFLICT purely from "some other live binding names the same 4-KiB
 * PFN with the opposite class", and every lookup must agree with it.
 *
 * A disagreement here is exactly the silent-corruption failure mode: a missed
 * CONFLICT hands the submit path a cache class that does not match the CPU
 * mapping of an aliasing binding. */
#define AGXW_DIFF_BINDINGS 64u
#define AGXW_DIFF_KEYS 24u
#define AGXW_DIFF_PAGES 7u
#define AGXW_DIFF_STEPS 4000u

struct agxw_diff_model {
    int live;
    uint64_t physical;
    uint8_t cache_class;
};

static uint32_t agxw_diff_random(uint32_t *state)
{
    uint32_t value = *state;

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

/* The model reasons in 4-KiB PFNs on purpose: it never assumes the collapse
 * the implementation now performs. */
static int agxw_diff_model_conflicts(
    const struct agxw_diff_model *model, uint32_t self)
{
    uint32_t other;
    uint32_t mine;

    for (mine = 0u; mine < AGXW_DIRECT_BINDING_SUBPAGES; mine++) {
        uint64_t pfn = (model[self].physical >>
                        AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + mine;

        for (other = 0u; other < AGXW_DIFF_KEYS; other++) {
            uint32_t theirs;

            if (other == self || !model[other].live ||
                model[other].cache_class == model[self].cache_class)
                continue;
            for (theirs = 0u; theirs < AGXW_DIRECT_BINDING_SUBPAGES;
                 theirs++) {
                if ((model[other].physical >>
                     AGXW_DIRECT_BINDING_SUBPAGE_SHIFT) + theirs == pfn)
                    return 1;
            }
        }
    }
    return 0;
}

static void test_native_page_index_matches_subpage_model(void)
{
    struct agxw_direct_binding_entry bindings[AGXW_DIFF_BINDINGS];
    struct agxw_direct_pfn_entry pfns[
        AGXW_DIFF_BINDINGS * AGXW_DIRECT_BINDING_SUBPAGES];
    struct agxw_direct_binding_registry registry;
    struct agxw_diff_model model[AGXW_DIFF_KEYS];
    uint32_t state = 0x9e3779b9u;
    uint32_t step;
    int mismatches = 0;
    int conflicts_seen = 0;
    int shared_pages_seen = 0;

    memset(model, 0, sizeof(model));
    check(agxw_direct_binding_registry_init(
              &registry, bindings, AGXW_DIFF_BINDINGS, pfns,
              AGXW_DIFF_BINDINGS * AGXW_DIRECT_BINDING_SUBPAGES) ==
              AGXW_DIRECT_BINDING_OK,
          "differential registry initializes");
    for (step = 0u; step < AGXW_DIFF_STEPS; step++) {
        uint32_t index = agxw_diff_random(&state) % AGXW_DIFF_KEYS;
        uint32_t action = agxw_diff_random(&state) % 4u;
        struct agxw_direct_binding_key subject =
            key((uintptr_t)0x1000u + index, 1u,
                UINT64_C(0x100000000) +
                    (uint64_t)index * AGXW_DIRECT_BINDING_PAGE_SIZE);
        enum agxw_direct_cache_class observed = AGXW_DIRECT_CACHE_UNKNOWN;
        uint64_t physical;
        enum agxw_direct_cache_class cache_class;
        int expected;
        int actual;
        uint32_t probe;

        if (action == 3u && model[index].live) {
            check(agxw_direct_binding_registry_remove(
                      &registry, &subject) == AGXW_DIRECT_BINDING_OK,
                  "differential remove retires a live binding");
            model[index].live = 0;
        } else {
            /* Deliberately few distinct pages so aliases -- and therefore
             * cross-class conflicts -- occur constantly. */
            physical = UINT64_C(0x400000) +
                (uint64_t)(agxw_diff_random(&state) % AGXW_DIFF_PAGES) *
                    AGXW_DIRECT_BINDING_PAGE_SIZE;
            cache_class = (agxw_diff_random(&state) & 1u) != 0u
                              ? AGXW_DIRECT_CACHE_WRITEBACK
                              : AGXW_DIRECT_CACHE_WRITECOMBINED;
            check(agxw_direct_binding_registry_publish(
                      &registry, &subject, (uintptr_t)0x2000u + index, 5u,
                      physical, cache_class, NULL) ==
                      AGXW_DIRECT_BINDING_OK,
                  "differential publish succeeds");
            model[index].live = 1;
            model[index].physical = physical;
            model[index].cache_class = (uint8_t)cache_class;
        }
        for (probe = 0u; probe < AGXW_DIFF_KEYS; probe++) {
            struct agxw_direct_binding_key probe_key =
                key((uintptr_t)0x1000u + probe, 1u,
                    UINT64_C(0x100000000) +
                        (uint64_t)probe * AGXW_DIRECT_BINDING_PAGE_SIZE);

            if (!model[probe].live) {
                expected = AGXW_DIRECT_BINDING_NOT_FOUND;
            } else if (agxw_diff_model_conflicts(model, probe)) {
                expected = AGXW_DIRECT_BINDING_CONFLICT;
                conflicts_seen = 1;
            } else {
                expected = AGXW_DIRECT_BINDING_OK;
            }
            actual = agxw_direct_binding_registry_lookup(
                &registry, &probe_key, model[probe].live
                                           ? model[probe].physical
                                           : UINT64_C(0x400000),
                &observed, NULL, NULL, NULL);
            if (actual != expected)
                mismatches++;
            if (expected == AGXW_DIRECT_BINDING_OK &&
                observed != (enum agxw_direct_cache_class)
                                model[probe].cache_class)
                mismatches++;
        }
        if (registry.pfn_live < registry.binding_live)
            shared_pages_seen = 1;
    }
    check(mismatches == 0,
          "native-page cross-index agrees with the 4-KiB subpage model");
    check(conflicts_seen == 1,
          "the differential workload actually exercised cross-class aliases");
    check(shared_pages_seen == 1,
          "the differential workload actually exercised shared native pages");
    check(registry.pfn_live <= registry.binding_live,
          "one native page is indexed once no matter how many bindings share it");
}

int main(void)
{
    test_publish_lookup_remove();
    test_conflicting_cache_alias();
    test_generation_and_owner_invalidation();
    test_rebind_and_rehash();
    test_same_class_alias_lifetime();
    test_stale_index_and_saturated_publish();
    test_native_page_index_matches_subpage_model();
    test_wc_certificate_authority();
    test_wc_page_certificate_cache();
    test_read_range_certificate_authority();
    test_read_range_certificate_cache();
    printf("agxw-direct-binding: PASS (%d checks)\n", g_checks);
    return 0;
}
