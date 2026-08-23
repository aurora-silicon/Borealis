/* SPDX-License-Identifier: MIT */
#ifndef AGXW_DIRECT_BINDING_H
#define AGXW_DIRECT_BINDING_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_DIRECT_BINDING_PAGE_SHIFT 14u
#define AGXW_DIRECT_BINDING_PAGE_SIZE (UINT64_C(1) << AGXW_DIRECT_BINDING_PAGE_SHIFT)
#define AGXW_DIRECT_BINDING_SUBPAGE_SHIFT 12u
#define AGXW_DIRECT_BINDING_SUBPAGES 4u

enum agxw_direct_cache_class {
    AGXW_DIRECT_CACHE_UNKNOWN = 0,
    AGXW_DIRECT_CACHE_WRITEBACK = 1,
    AGXW_DIRECT_CACHE_WRITECOMBINED = 2,
};

enum agxw_direct_binding_result {
    AGXW_DIRECT_BINDING_OK = 0,
    AGXW_DIRECT_BINDING_NOT_FOUND = 1,
    AGXW_DIRECT_BINDING_STALE = 2,
    AGXW_DIRECT_BINDING_CONFLICT = 3,
    AGXW_DIRECT_BINDING_INVALID = -1,
    AGXW_DIRECT_BINDING_FULL = -2,
};

struct agxw_direct_binding_key {
    uintptr_t process_cookie;
    uint64_t process_generation;
    uint64_t gpu_va;
};

struct agxw_direct_binding_entry {
    struct agxw_direct_binding_key key;
    uintptr_t allocation_cookie;
    uint64_t allocation_generation;
    uint64_t physical_address;
    uint64_t binding_generation;
    uint8_t cache_class;
    uint8_t state;
    uint8_t reserved[6];
};

struct agxw_direct_pfn_entry {
    uint64_t pfn;
    uint32_t writeback_refs;
    uint32_t writecombined_refs;
    uint8_t state;
    uint8_t reserved[7];
};

struct agxw_direct_binding_registry {
    struct agxw_direct_binding_entry *bindings;
    struct agxw_direct_pfn_entry *pfns;
    uint32_t binding_capacity;
    uint32_t pfn_capacity;
    uint32_t binding_live;
    uint32_t binding_tombstones;
    uint32_t pfn_live;
    uint32_t pfn_tombstones;
    uint64_t next_binding_generation;
};

/* A persistent WC certificate is usable only while every identity is
 * exact. The UAT epoch covers leaf bytes and permissions. The process epoch
 * covers PFN, allocation lifetime, and CPU cache-class provenance in the
 * direct-binding registry. Ranges are compared byte-for-byte by the helper
 * below; hashes are diagnostics, never authority. */
struct agxw_wc_binding_certificate_key {
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uintptr_t process_cookie;
    uint64_t process_generation;
    uint64_t binding_mutation_generation;
    uint64_t pfn_conflict_generation;
    uint32_t vm_id;
    uint32_t reserved;
};

enum agxw_wc_binding_certificate_match {
    AGXW_WC_CERTIFICATE_MATCH = 0,
    AGXW_WC_CERTIFICATE_COLD = 1,
    AGXW_WC_CERTIFICATE_UAT_CHANGED = 2,
    AGXW_WC_CERTIFICATE_PROCESS_CHANGED = 3,
    AGXW_WC_CERTIFICATE_BINDING_CHANGED = 4,
    AGXW_WC_CERTIFICATE_RANGES_CHANGED = 5,
    AGXW_WC_CERTIFICATE_INVALID = -1,
};

#define AGXW_WC_PAGE_CERTIFICATE_WAYS 4u

struct agxw_wc_page_certificate_entry {
    uint64_t gpu_va;
    uint64_t physical_address;
    uint32_t last_used;
    uint32_t reserved;
};

struct agxw_wc_page_certificate_table {
    struct agxw_wc_page_certificate_entry *entries;
    uint32_t capacity;
    uint32_t live;
    uint32_t use_serial;
    uint32_t reserved;
};

int agxw_wc_binding_certificate_key_match(
    const struct agxw_wc_binding_certificate_key *cached_key,
    const struct agxw_wc_binding_certificate_key *requested_key,
    enum agxw_wc_binding_certificate_match *miss_reason);

int agxw_wc_binding_certificate_pages_eligible(
    uint64_t pages, uint64_t direct_pages, uint64_t shadow_pages,
    uint64_t unmapped_pages, uint64_t writeback_pages,
    uint64_t writecombined_pages);

int agxw_wc_page_certificate_table_init(
    struct agxw_wc_page_certificate_table *table,
    struct agxw_wc_page_certificate_entry *entries,
    uint32_t capacity);

void agxw_wc_page_certificate_table_reset(
    struct agxw_wc_page_certificate_table *table);

int agxw_wc_page_certificate_lookup(
    struct agxw_wc_page_certificate_table *table,
    uint64_t gpu_va, uint64_t *physical_address);

int agxw_wc_page_certificate_publish(
    struct agxw_wc_page_certificate_table *table,
    uint64_t gpu_va, uint64_t physical_address, int *inserted);

int agxw_direct_binding_registry_init(
    struct agxw_direct_binding_registry *registry,
    struct agxw_direct_binding_entry *bindings,
    uint32_t binding_capacity,
    struct agxw_direct_pfn_entry *pfns,
    uint32_t pfn_capacity);

int agxw_direct_binding_registry_publish(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class,
    uint64_t *binding_generation);

int agxw_direct_binding_registry_remove(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key);

uint32_t agxw_direct_binding_registry_remove_process(
    struct agxw_direct_binding_registry *registry,
    uintptr_t process_cookie,
    uint64_t process_generation);

uint32_t agxw_direct_binding_registry_remove_allocation(
    struct agxw_direct_binding_registry *registry,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation);

int agxw_direct_binding_registry_lookup(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint64_t physical_address,
    enum agxw_direct_cache_class *cache_class,
    uint64_t *binding_generation,
    uintptr_t *allocation_cookie,
    uint64_t *allocation_generation);

/* Returns 1 if the exact native page or existing VA binding currently shares
 * any 4-KiB PFN with the opposite CPU cache class, 0 if it does not, and a
 * negative result for malformed registry state. */
int agxw_direct_binding_registry_pfn_conflicts(
    const struct agxw_direct_binding_registry *registry,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class);

int agxw_direct_binding_registry_key_conflicts(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key);

int agxw_direct_binding_registry_rehash(
    struct agxw_direct_binding_registry *destination,
    const struct agxw_direct_binding_registry *source);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_DIRECT_BINDING_H */
