/* SPDX-License-Identifier: MIT */
#ifndef AGXW_CDD_COPY_H
#define AGXW_CDD_COPY_H

#include <stddef.h>
#include <stdint.h>

/* Keep one mapping well below Windows' signed MDL.Size ceiling. */
#define AGXW_CDD_COPY_BATCH_BYTES (UINT64_C(8) * 1024u * 1024u)
#define AGXW_CDD_COPY_MAX_BATCHES 4u
#define AGXW_CDD_COPY_MAX_BYTES \
    (AGXW_CDD_COPY_BATCH_BYTES * AGXW_CDD_COPY_MAX_BATCHES)
#define AGXW_CDD_COPY_MAX_ROW_MAPS 128u
#define AGXW_CDD_COPY_LOCK_BUDGET_US 50000u
#define AGXW_CDD_COPY_NATIVE_PAGE_BYTES 16384u
#define AGXW_CDD_COPY_MAX_NATIVE_PAGES 512u

enum agxw_cdd_content_authority {
    AGXW_CDD_AUTHORITY_PRESERVE = 0,
    AGXW_CDD_AUTHORITY_ALIAS = 1,
    AGXW_CDD_AUTHORITY_GPU = 2,
};

struct agxw_cdd_linear_plan {
    uint64_t byte_count;
    uint32_t batch_count;
    uint32_t mapping_count;
};

struct agxw_cdd_rect_plan {
    uint64_t destination_page_base;
    uint64_t destination_span_bytes;
    uint32_t destination_page_count;
    uint32_t source_alias_spans;
};

/* Plan a bounded whole-surface copy.  No legal plan can fall back to a
 * per-page loop: an unavailable/oversize request is rejected outright. */
int agxw_cdd_linear_plan(uint64_t byte_count,
                         struct agxw_cdd_linear_plan *plan);
int agxw_cdd_linear_plan_offsets(uint64_t byte_count,
                                 size_t source_page_offset,
                                 size_t destination_page_offset,
                                 struct agxw_cdd_linear_plan *plan);

/* Return the next copy size for two independently page-offset mappings. */
size_t agxw_cdd_batch_chunk(size_t remaining,
                            size_t source_page_offset,
                            size_t destination_page_offset);

/* Plan one strided dirty rectangle into one destination batch mapping.  The
 * source remains row-addressed, but its maximum alias-map count is proven
 * before the destination is changed. */
int agxw_cdd_rect_plan(uint64_t source_offset, uint64_t source_pitch,
                       uint64_t destination_offset,
                       uint64_t destination_pitch,
                       uint64_t row_bytes, uint32_t row_count,
                       struct agxw_cdd_rect_plan *plan);

/* Conservatively account a row path before its first destination write. */
int agxw_cdd_row_map_count_add(uint64_t rows, uint64_t bytes_per_row,
                               uint32_t mappings_per_span,
                               uint32_t *mapping_count);

/* Alias-first content authority: blank alternate views never overwrite
 * already-published destination bytes. */
enum agxw_cdd_content_authority agxw_cdd_choose_content_authority(
    int alias_has_content, int gpu_has_content);

/* QPC deadline helper used between bounded batches. */
int agxw_cdd_qpc_budget_expired(uint64_t start, uint64_t now,
                                uint64_t frequency,
                                uint32_t budget_us);

#endif /* AGXW_CDD_COPY_H */
