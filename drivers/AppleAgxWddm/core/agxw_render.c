/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_render.h"

#include <string.h>

int agxw_render_build(
    const void *command,
    uint32_t command_size,
    void *dma,
    uint32_t dma_capacity,
    void *private_data,
    uint32_t private_capacity,
    struct agxw_render_build_result *result)
{
    struct agxw_dma_header header;
    struct agxw_submit_private submit;
    uint32_t required_dma;

    if (result != NULL)
        memset(result, 0, sizeof(*result));
    if (command == NULL || dma == NULL || private_data == NULL ||
        result == NULL)
        return AGXW_RENDER_BUILD_ERR_ARGUMENT;
    if (command_size == 0u || command_size > AGXW_MAX_CMDBUF_BYTES)
        return AGXW_RENDER_BUILD_ERR_COMMAND;
    if (command_size > UINT32_MAX - (uint32_t)sizeof(header))
        return AGXW_RENDER_BUILD_ERR_COMMAND;
    required_dma = (uint32_t)sizeof(header) + command_size;
    if (dma_capacity < required_dma)
        return AGXW_RENDER_BUILD_ERR_DMA_SPACE;
    if (private_capacity < sizeof(submit))
        return AGXW_RENDER_BUILD_ERR_PRIVATE_SPACE;

    memset(&header, 0, sizeof(header));
    header.magic = AGXW_DMA_MAGIC;
    header.header_size = (uint32_t)sizeof(header);
    header.cmdbuf_size = command_size;

    memset(&submit, 0, sizeof(submit));
    /* DxgkDdiRender has no UMD read-set sideband.  Keep this legacy producer
     * explicitly on v2; SubmitCommandVirtual from the Honeykrisp winsys is the
     * coherency-complete v3 path. */
    submit.version = AGXW_SUBMIT_PRIVATE_VERSION_V2;
    submit.struct_size = (uint32_t)sizeof(submit);

    memcpy(dma, &header, sizeof(header));
    memcpy((unsigned char *)dma + sizeof(header), command, command_size);
    memcpy(private_data, &submit, sizeof(submit));
    result->dma_bytes = required_dma;
    result->private_bytes = (uint32_t)sizeof(submit);
    return AGXW_RENDER_BUILD_OK;
}
