/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_RENDER_H
#define AGXW_RENDER_H

/*
 * Portable DxgkDdiRender payload builder.
 *
 * The classic Render DDI is only a command-buffer translation boundary.  It
 * does not reserve an AGX queue, publish firmware work, or own a scheduler
 * fence.  The WDDM 2 GPUVA path performs those operations later in
 * DxgkDdiSubmitCommandVirtual.  Keeping this byte-level step portable makes
 * the UTM-style command-to-DMA contract independently testable.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_contract.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_render_build_status {
    AGXW_RENDER_BUILD_OK = 0,
    AGXW_RENDER_BUILD_ERR_ARGUMENT = -1,
    AGXW_RENDER_BUILD_ERR_COMMAND = -2,
    AGXW_RENDER_BUILD_ERR_DMA_SPACE = -3,
    AGXW_RENDER_BUILD_ERR_PRIVATE_SPACE = -4
};

struct agxw_render_build_result {
    uint32_t dma_bytes;
    uint32_t private_bytes;
};

/*
 * Wrap one complete flat AGX command stream in AGXW_DMA_HEADER and emit the
 * zero-sync v1 private record.  No output byte is changed on failure.
 */
int agxw_render_build(
    const void *command,
    uint32_t command_size,
    void *dma,
    uint32_t dma_capacity,
    void *private_data,
    uint32_t private_capacity,
    struct agxw_render_build_result *result);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_RENDER_H */
