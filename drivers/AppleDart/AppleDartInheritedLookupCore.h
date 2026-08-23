/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_INHERITED_LOOKUP_CORE_H
#define NTASI_APPLE_DART_INHERITED_LOOKUP_CORE_H

#include "AppleDartCore.h"

#include <stddef.h>

#define NTASI_DART_INHERITED_TABLE_ENTRIES 2048u
#define NTASI_DART_INHERITED_L2_SPAN \
    ((uint64_t)NTASI_DART_INHERITED_TABLE_ENTRIES * NTASI_DART_PAGE_SIZE)
#define NTASI_DART_INHERITED_ROOT_SPAN \
    ((uint64_t)NTASI_DART_INHERITED_TABLE_ENTRIES * \
     NTASI_DART_INHERITED_L2_SPAN)

enum ntasi_dart_inherited_lookup_status {
    NTASI_DART_INHERITED_LOOKUP_OK = 0,
    NTASI_DART_INHERITED_LOOKUP_ERR_ARGUMENT = -100,
    NTASI_DART_INHERITED_LOOKUP_ERR_ALIGN = -101,
    NTASI_DART_INHERITED_LOOKUP_ERR_RANGE = -102,
    NTASI_DART_INHERITED_LOOKUP_ERR_MAP = -103,
    NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND = -104,
    NTASI_DART_INHERITED_LOOKUP_ERR_WIRE = -105,
    NTASI_DART_INHERITED_LOOKUP_ERR_AMBIGUOUS = -106,
};

struct ntasi_dart_inherited_lookup_ops {
    int (*map_table)(void *opaque, uint64_t physical_address,
                     const uint64_t **cpu_address);
    void (*unmap_table)(void *opaque, const uint64_t *cpu_address,
                        uint64_t physical_address);
};

/*
 * Read-only search of one inherited T8110 root for a physically contiguous
 * range. `vm_base` supplies the high DVA aperture bits that are not encoded
 * in this root. The target PA must be 16-KiB aligned; length is rounded up to
 * whole DART pages. No page-table entry or DART register is ever written.
 */
int ntasi_dart_inherited_find_mapping(
    const uint64_t root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    uint64_t vm_base, uint64_t target_physical, uint64_t length,
    const struct ntasi_dart_inherited_lookup_ops *ops, void *opaque,
    uint64_t *iova);

/*
 * Read-only intersection scan of two inherited roots. A candidate is a
 * physically contiguous run mapped at the same IOVA to the same physical
 * pages in both roots. Exactly one run of at least `minimum_length` must
 * exist; zero or multiple qualifying runs fail closed. This is the retained
 * framebuffer discovery seam used when dxgkrnl has no POST record for a
 * separately enumerated adapter. No page-table entry or DART register is
 * written.
 */
int ntasi_dart_inherited_find_unique_common_run(
    const uint64_t first_root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    const struct ntasi_dart_inherited_lookup_ops *first_ops,
    void *first_opaque,
    const uint64_t second_root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    const struct ntasi_dart_inherited_lookup_ops *second_ops,
    void *second_opaque, uint64_t vm_base, uint64_t minimum_length,
    uint64_t *iova, uint64_t *physical_address, uint64_t *mapped_length);

#endif
