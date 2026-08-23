/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_NATIVE_TRANSPORT_H
#define NTASI_AIC_NATIVE_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Host-testable wire contract for the private native-AIC transport.  This is
 * deliberately separate from ACPI/CSRT: a future firmware producer may put
 * these bytes in a vendor table, but the HAL must validate the complete
 * object before it uses a single MMIO address or private line.
 *
 * All multi-byte fields are little-endian.  The fixed header is 48 bytes and
 * each CPU entry starts at header_size + index * cpu_stride:
 *
 *   0x00 u32 signature        "NAIC"
 *   0x04 u16 version
 *   0x06 u16 header_size
 *   0x08 u32 total_size
 *   0x0c u32 flags
 *   0x10 u64 shared_page_pa
 *   0x18 u32 shared_page_size
 *   0x1c u32 cpu_stride
 *   0x20 u32 cpu_count
 *   0x24 u32 doorbell_count
 *   0x28 u8  checksum        whole-table byte sum, including this field, is 0
 *   0x29 u8[3] reserved0
 *   0x2c u32 reserved1
 *
 * CPU entry (16 bytes of meaningful wire data; cpu_stride may leave a
 * forward-compatible tail after it):
 *
 *   0x00 u64 MPIDR_EL1
 *   0x08 u32 flat AIC IRQ
 *   0x0c u8  AIC2 target code (low four bits)
 *   0x0d u8[3] reserved
 */
#define NTASI_AIC_NATIVE_TRANSPORT_SIGNATURE UINT32_C(0x4349414e)
#define NTASI_AIC_NATIVE_TRANSPORT_VERSION UINT16_C(1)
#define NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE UINT16_C(48)
#define NTASI_AIC_NATIVE_TRANSPORT_ENTRY_SIZE UINT32_C(16)
#define NTASI_AIC_NATIVE_TRANSPORT_MAX_CPUS UINT32_C(32)
#define NTASI_AIC_NATIVE_TRANSPORT_PAGE_SIZE UINT32_C(4096)
#define NTASI_AIC_NATIVE_TRANSPORT_MIN_CPU_STRIDE UINT32_C(64)
#define NTASI_AIC_NATIVE_TRANSPORT_CPU_STRIDE_ALIGNMENT UINT32_C(64)
#define NTASI_AIC_NATIVE_TRANSPORT_PRIVATE_MIN_IRQ UINT32_C(4)
#define NTASI_AIC_NATIVE_TRANSPORT_MAX_TABLE_SIZE \
    (UINT32_C(48) + NTASI_AIC_NATIVE_TRANSPORT_MAX_CPUS * UINT32_C(0x1000))

enum ntasi_aic_native_transport_status {
    NTASI_AIC_NATIVE_TRANSPORT_OK = 0,
    NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT = -1,
    NTASI_AIC_NATIVE_TRANSPORT_ERR_SIZE = -2,
    NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT = -3,
    NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE = -4,
    NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION = -5,
};

struct ntasi_aic_native_transport_cpu {
    uint64_t mpidr;
    uint32_t flat_irq;
    uint8_t target_code;
};

struct ntasi_aic_native_transport_table {
    uint32_t flags;
    uint64_t shared_page_pa;
    uint32_t shared_page_size;
    uint32_t cpu_stride;
    uint32_t cpu_count;
    uint32_t doorbell_count;
    struct ntasi_aic_native_transport_cpu cpus
        [NTASI_AIC_NATIVE_TRANSPORT_MAX_CPUS];
};

struct ntasi_aic_native_irq_interval {
    uint32_t first;
    uint32_t last;
};

struct ntasi_aic_native_private_range {
    uint32_t first;
    uint32_t last;
};

int ntasi_aic_native_transport_parse(
    const uint8_t *bytes, size_t size, uint32_t flat_irq_limit,
    struct ntasi_aic_native_transport_table *table);

int ntasi_aic_native_transport_find_cpu(
    const struct ntasi_aic_native_transport_table *table, uint64_t mpidr,
    uint32_t *flat_irq, uint8_t *target_code);

/*
 * Carve one aligned private range from the free part of [4, nr_irq).  The
 * occupied intervals may be in any order, but must themselves be valid and
 * non-overlapping.  Candidates are considered from the highest aligned
 * address downward so the result is deterministic and naturally avoids the
 * low Windows-visible/device allocation window when one is supplied.
 */
int ntasi_aic_native_carve_private_range(
    uint32_t nr_irq, uint32_t requested_count, uint32_t alignment,
    const struct ntasi_aic_native_irq_interval *occupied,
    size_t occupied_count, struct ntasi_aic_native_private_range *range);

/* Require exactly one private line for each parsed CPU entry. */
int ntasi_aic_native_transport_validate_private_range(
    const struct ntasi_aic_native_transport_table *table,
    const struct ntasi_aic_native_private_range *range,
    uint32_t nr_irq);

#endif
