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

int agxw_direct_binding_registry_rehash(
    struct agxw_direct_binding_registry *destination,
    const struct agxw_direct_binding_registry *source);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_DIRECT_BINDING_H */
