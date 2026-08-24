/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_CSRT_TABLE_H
#define NTASI_AIC2_CSRT_TABLE_H

#include <stddef.h>
#include <stdint.h>

#include "aic_csrt_common.h"
#include "aic2_csrt.h"

#define NTASI_AIC2_CSRT_TABLE_SIZE                                           \
    (NTASI_CSRT_HEADER_SIZE + NTASI_CSRT_GROUP_HEADER_SIZE +                 \
     NTASI_CSRT_DESCRIPTOR_HEADER_SIZE +                                    \
     (uint32_t)sizeof(struct ntasi_aic2_csrt_v1))

/*
 * Optional trailing published-GSIV <-> physical-AIC-line alias section,
 * appended after the fixed 144-byte ntasi_aic2_csrt_v1 payload inside the
 * same CSRT interrupt-controller descriptor. See aic_native.h's
 * NTASI_AIC_NATIVE_ALIAS_TAIL_* comment for the exact wire format and the
 * backward-compatibility rule (absent tail == zero aliases == today's
 * behavior). These constants mirror aic_native.h's on purpose: this header
 * builds/parses the ACPI envelope bytes, aic_native.h decodes the same bytes
 * at HAL-runtime, and the two must never diverge.
 */
/*
 * Defined from the shared constants in aic_csrt_common.h rather than repeated
 * here. The values are unchanged -- every byte these names have ever produced
 * is the same byte -- but there is now one place to change, and AIC3 builds
 * its tail from the same source.
 */
#define NTASI_AIC2_CSRT_ALIAS_SIGNATURE NTASI_CSRT_ALIAS_SIGNATURE
#define NTASI_AIC2_CSRT_ALIAS_VERSION NTASI_CSRT_ALIAS_VERSION
#define NTASI_AIC2_CSRT_ALIAS_HEADER_SIZE NTASI_CSRT_ALIAS_HEADER_SIZE
#define NTASI_AIC2_CSRT_ALIAS_ENTRY_SIZE NTASI_CSRT_ALIAS_ENTRY_SIZE
#define NTASI_AIC2_CSRT_ALIAS_MAX_COUNT NTASI_CSRT_ALIAS_MAX_COUNT

struct ntasi_aic2_csrt_alias_entry_v1 {
    uint32_t published_gsiv;
    uint32_t physical_irq;
};

#define NTASI_AIC2_CSRT_TABLE_MAX_SIZE                                       \
    (NTASI_AIC2_CSRT_TABLE_SIZE + NTASI_AIC2_CSRT_ALIAS_HEADER_SIZE +        \
     NTASI_AIC2_CSRT_ALIAS_MAX_COUNT * NTASI_AIC2_CSRT_ALIAS_ENTRY_SIZE)

/* Emit one standards-conforming CSRT containing one AIC2 controller group. */
int ntasi_aic2_csrt_build(uint8_t *table, size_t capacity,
                          const struct ntasi_aic2_csrt_v1 *payload,
                          size_t *table_length);

/*
 * Same as ntasi_aic2_csrt_build(), but appends an alias tail when
 * alias_count > 0. Passing alias_count == 0 (aliases may then be NULL)
 * produces byte-for-byte the same table as ntasi_aic2_csrt_build() -- no tail
 * is written at all, not even an empty header.
 */
int ntasi_aic2_csrt_build_with_aliases(
    uint8_t *table, size_t capacity, const struct ntasi_aic2_csrt_v1 *payload,
    const struct ntasi_aic2_csrt_alias_entry_v1 *aliases, size_t alias_count,
    size_t *table_length);

/*
 * Validate the complete ACPI/CSRT envelope and copy out the AIC2 vendor data.
 * The returned payload must still pass ntasi_aic2_layout_from_csrt() before
 * any MMIO mapping or private HAL registration is attempted.
 */
int ntasi_aic2_csrt_parse(const uint8_t *table, size_t table_length,
                          struct ntasi_aic2_csrt_v1 *payload);

/*
 * Same as ntasi_aic2_csrt_parse(), but also decodes the optional alias tail
 * into aliases[0..*alias_count). max_aliases bounds the caller's buffer; a
 * table whose tail has more entries than max_aliases returns
 * NTASI_CSRT_ERR_SIZE without partially filling aliases. A table with no
 * tail at all always succeeds with *alias_count == 0, regardless of
 * max_aliases (including 0), which is what makes ntasi_aic2_csrt_parse() a
 * strict subset of this function.
 */
int ntasi_aic2_csrt_parse_with_aliases(
    const uint8_t *table, size_t table_length,
    struct ntasi_aic2_csrt_v1 *payload,
    struct ntasi_aic2_csrt_alias_entry_v1 *aliases, size_t max_aliases,
    size_t *alias_count);

#endif
