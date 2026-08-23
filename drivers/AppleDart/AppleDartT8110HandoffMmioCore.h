/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_T8110_HANDOFF_MMIO_CORE_H
#define NTASI_APPLE_DART_T8110_HANDOFF_MMIO_CORE_H

#include <stdint.h>

#define NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET 0x0000u
#define NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET 0x0008u
#define NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET 0x000cu
#define NTASI_DART_T8110_HANDOFF_PROTECT_OFFSET 0x0200u
#define NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET 0x0080u
#define NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET 0x1000u
#define NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET 0x1400u
#define NTASI_DART_T8110_HANDOFF_REGISTER_STRIDE 4u

#define NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_MASK 0x0f000000u
#define NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_SHIFT 24u
#define NTASI_DART_T8110_HANDOFF_PARAMS3_PA_WIDTH_MASK 0x3f000000u
#define NTASI_DART_T8110_HANDOFF_PARAMS3_PA_WIDTH_SHIFT 24u
#define NTASI_DART_T8110_HANDOFF_PARAMS4_SID_COUNT_MASK 0x000001ffu
#define NTASI_DART_T8110_HANDOFF_TCR_REMAP_MASK 0x00000f00u
#define NTASI_DART_T8110_HANDOFF_TCR_REMAP_ENABLE 0x00000080u
#define NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS 0x00000008u
#define NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DAPF 0x00000004u
#define NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DART 0x00000002u
#define NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE 0x00000001u
#define NTASI_DART_T8110_HANDOFF_TCR_ADOPT_ALLOWED_MASK                 \
    (NTASI_DART_T8110_HANDOFF_TCR_REMAP_MASK |                         \
     NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DAPF |                        \
     NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE)
#define NTASI_DART_T8110_HANDOFF_TTBR_ADDRESS_MASK 0x3ffffffcu
#define NTASI_DART_T8110_HANDOFF_TTBR_VALID 0x00000001u
#define NTASI_DART_T8110_HANDOFF_TLB_BUSY 0x80000000u
#define NTASI_DART_T8110_HANDOFF_TLB_FLUSH_SID 0x00000100u
#define NTASI_DART_T8110_HANDOFF_PAGE_SHIFT 14u
#define NTASI_DART_T8110_HANDOFF_MAX_SID 255u
#define NTASI_DART_T8110_HANDOFF_MAX_POLLS 4096u

enum ntasi_dart_t8110_handoff_mmio_status {
    NTASI_DART_T8110_HANDOFF_MMIO_OK = 0,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT = -80,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO = -81,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_PARAMS = -82,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR = -83,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_TTBR = -84,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE = -85,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY = -86,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT = -87,
};

struct ntasi_dart_t8110_handoff_mmio_io {
    void *context;
    int (*read32)(void *context, uint32_t offset, uint32_t *value);
    int (*write32)(void *context, uint32_t offset, uint32_t value);
    int (*barrier)(void *context);
};

struct ntasi_dart_t8110_handoff_snapshot {
    uint32_t params1;
    uint32_t params3;
    uint32_t params4;
    uint32_t protect;
    uint32_t tcr;
    uint32_t ttbr;
    uint32_t tlb_command;
    uint64_t root_physical;
    uint16_t sid_count;
    uint8_t sid;
    uint8_t pa_width;
    uint8_t valid;
};

/*
 * Read-only adoption gate for one inherited T8110 stream. It validates the
 * live hardware parameters, requires translation with DART bypass disabled,
 * and decodes its valid TTBR without writing TCR, TTBR, protect, or
 * stream-enable state. T8110 may retain an inert REMAP field while REMAP_EN
 * is clear, and DCP may bypass DAPF while still translating through DART;
 * both measured states are safe to adopt. Four-level and enabled-remap modes
 * remain rejected because this core intentionally walks the inherited
 * three-level address format only.
 */
int ntasi_dart_t8110_handoff_attach(
    struct ntasi_dart_t8110_handoff_snapshot *snapshot,
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid);

/* Publish page-table writes, issue FLUSH_SID, and poll BUSY with a bound. */
int ntasi_dart_t8110_handoff_invalidate(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint32_t poll_attempts, uint32_t *poll_reads);

#endif
