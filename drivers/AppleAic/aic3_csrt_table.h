/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_CSRT_TABLE_H
#define NTASI_AIC3_CSRT_TABLE_H

#include <stddef.h>
#include <stdint.h>

#include "aic_csrt_common.h"
#include "aic3_csrt.h"

#define NTASI_AIC3_CSRT_TABLE_SIZE                                           \
    (NTASI_CSRT_HEADER_SIZE + NTASI_CSRT_GROUP_HEADER_SIZE +                 \
     NTASI_CSRT_DESCRIPTOR_HEADER_SIZE +                                    \
     (uint32_t)sizeof(struct ntasi_aic3_csrt_v1))

#define NTASI_AIC3_CSRT_TABLE_MAX_SIZE                                       \
    (NTASI_AIC3_CSRT_TABLE_SIZE + NTASI_CSRT_ALIAS_HEADER_SIZE +             \
     NTASI_CSRT_ALIAS_MAX_COUNT * NTASI_CSRT_ALIAS_ENTRY_SIZE)

/* Emit one standards-conforming CSRT containing one AIC3 controller group. */
int ntasi_aic3_csrt_build(uint8_t *table, size_t capacity,
                          const struct ntasi_aic3_csrt_v1 *payload,
                          size_t *table_length);

/*
 * Same as ntasi_aic3_csrt_build(), but appends the optional published-GSIV
 * alias tail when alias_count > 0. Passing alias_count == 0 (aliases may then
 * be NULL) produces byte-for-byte the same table as ntasi_aic3_csrt_build():
 * no tail is written at all, not even an empty header. That is the only
 * backward-compatible shape, and it is what makes the plain builder a
 * zero-alias special case rather than a separate format.
 *
 * The tail is generation-independent -- the HAL parses it with
 * ntasi_aic_native_parse_alias_tail() without consulting the AIC generation --
 * so these bytes are laid out identically to AIC2's.
 */
int ntasi_aic3_csrt_build_with_aliases(
    uint8_t *table, size_t capacity, const struct ntasi_aic3_csrt_v1 *payload,
    const struct ntasi_csrt_alias_entry_v1 *aliases, size_t alias_count,
    size_t *table_length);

/*
 * Validate the complete ACPI/CSRT envelope and copy out the AIC3 vendor data.
 * The returned payload must still pass ntasi_aic3_layout_from_csrt() before
 * any MMIO mapping or private HAL registration is attempted.
 */
int ntasi_aic3_csrt_parse(const uint8_t *table, size_t table_length,
                          struct ntasi_aic3_csrt_v1 *payload);

/*
 * Same as ntasi_aic3_csrt_parse(), but also decodes the optional alias tail
 * into aliases[0..*alias_count). max_aliases bounds the caller's buffer; a
 * table whose tail has more entries than max_aliases returns
 * NTASI_CSRT_ERR_SIZE without partially filling aliases. A table with no tail
 * at all always succeeds with *alias_count == 0 regardless of max_aliases
 * (including 0), which is what makes ntasi_aic3_csrt_parse() a thin wrapper
 * rather than a different acceptance rule.
 */
int ntasi_aic3_csrt_parse_with_aliases(
    const uint8_t *table, size_t table_length,
    struct ntasi_aic3_csrt_v1 *payload,
    struct ntasi_csrt_alias_entry_v1 *aliases, size_t max_aliases,
    size_t *alias_count);

#endif
