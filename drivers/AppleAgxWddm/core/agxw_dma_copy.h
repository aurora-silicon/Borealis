/* SPDX-License-Identifier: MIT */
#ifndef AGXW_DMA_COPY_H
#define AGXW_DMA_COPY_H

/*
 * Read a WDDM DMA buffer through the exact AGX UAT translation that firmware
 * and the GPU use.  DxgkDdiSubmitCommandVirtual supplies a GPU virtual address,
 * never a kernel CPU pointer.  The platform therefore supplies two bounded
 * physical-memory callbacks: one u64 reader for the UAT walk and one byte
 * reader for the translated payload.  This core performs no allocation and
 * has no WDK dependency.
 */

#include <stddef.h>
#include <stdint.h>

#include "agx_uat.h"
#include "agxw_contract.h"
#include "agxw_profile.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_dma_copy_status {
    AGXW_DMA_COPY_OK = 0,
    AGXW_DMA_COPY_ERR_ARGUMENT = -1,
    AGXW_DMA_COPY_ERR_RANGE = -2,
    AGXW_DMA_COPY_ERR_TRANSLATION = -3,
    AGXW_DMA_COPY_ERR_PERMISSION = -4,
    AGXW_DMA_COPY_ERR_READ = -5,
    AGXW_DMA_COPY_ERR_HEADER = -6,
    /* The DVA passed every bounds and quiesce check, but no retained,
     * published KMD submission binding covers it.  Distinct from ERR_RANGE on
     * purpose: ERR_RANGE means "this address is not one we may read", while
     * this means "the address is legal and the ledger no longer holds it",
     * i.e. the submission already retired.  Conflating the two made all four
     * TDR render captures report -2 with no way to tell whether the capture
     * was aimed at the wrong address or simply ran after abandonment. */
    AGXW_DMA_COPY_ERR_NOT_RETAINED = -7,
};

typedef int (*agxw_dma_read_physical_fn)(
    void *context, uint64_t physical_address, void *destination, size_t size);

struct agxw_dma_copy_source {
    ntasi_agx_read64_fn read64;
    agxw_dma_read_physical_fn read;
    void *context;
    uint64_t ttbat_physical;
    uint32_t vm_id;
};

/* Copy one non-empty range.  On a translation/read failure, failure_va is the
 * first GPU VA that was not copied (optional).  The caller serializes page
 * table updates for the duration of this call. */
int agxw_dma_copy_from_gpu(
    const struct agxw_dma_copy_source *source,
    uint64_t gpu_va,
    void *destination,
    size_t size,
    uint64_t *failure_va);

/* Fetch and validate AGXW_DMA_HEADER, then copy only its verbatim AGX command
 * payload to cmdbuf_out.  declared_size is DXGKARG_SUBMITCOMMANDVIRTUAL's
 * DmaBufferSize and must match the header exactly. */
int agxw_dma_fetch_command(
    const struct agxw_dma_copy_source *source,
    uint64_t gpu_va,
    uint32_t declared_size,
    void *cmdbuf_out,
    size_t cmdbuf_capacity,
    struct agxw_dma_header *header_out,
    uint64_t *failure_va);

int agxw_dma_copy_from_gpu_profile(
    const struct agxw_hardware_profile *profile,
    const struct agxw_dma_copy_source *source, uint64_t gpu_va,
    void *destination, size_t size, uint64_t *failure_va);
int agxw_dma_fetch_command_profile(
    const struct agxw_hardware_profile *profile,
    const struct agxw_dma_copy_source *source, uint64_t gpu_va,
    uint32_t declared_size, void *cmdbuf_out, size_t cmdbuf_capacity,
    struct agxw_dma_header *header_out, uint64_t *failure_va);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_DMA_COPY_H */
