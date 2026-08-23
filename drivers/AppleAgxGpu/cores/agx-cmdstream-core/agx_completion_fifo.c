/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_completion_fifo.h"

#include <string.h>

void ntasi_agx_completion_fifo_init(
    struct ntasi_agx_completion_fifo *fifo)
{
    if (fifo != NULL)
        memset(fifo, 0, sizeof(*fifo));
}

int ntasi_agx_completion_fifo_push(
    struct ntasi_agx_completion_fifo *fifo, uintptr_t cookie)
{
    if (fifo == NULL || cookie == (uintptr_t)0)
        return NTASI_AGX_COMPLETION_FIFO_ERR_ARGUMENT;
    if (fifo->count >= NTASI_AGX_COMPLETION_FIFO_MAX)
        return NTASI_AGX_COMPLETION_FIFO_ERR_FULL;
    if (fifo->entries[fifo->tail] != (uintptr_t)0)
        return NTASI_AGX_COMPLETION_FIFO_ERR_STALE;
    fifo->entries[fifo->tail] = cookie;
    fifo->tail = (fifo->tail + 1u) % NTASI_AGX_COMPLETION_FIFO_MAX;
    fifo->count++;
    return NTASI_AGX_COMPLETION_FIFO_OK;
}

int ntasi_agx_completion_fifo_peek(
    const struct ntasi_agx_completion_fifo *fifo, uintptr_t *out_cookie)
{
    if (fifo == NULL || out_cookie == NULL)
        return NTASI_AGX_COMPLETION_FIFO_ERR_ARGUMENT;
    if (fifo->count == 0)
        return NTASI_AGX_COMPLETION_FIFO_ERR_EMPTY;
    if (fifo->head >= NTASI_AGX_COMPLETION_FIFO_MAX ||
        fifo->entries[fifo->head] == (uintptr_t)0)
        return NTASI_AGX_COMPLETION_FIFO_ERR_STALE;
    *out_cookie = fifo->entries[fifo->head];
    return NTASI_AGX_COMPLETION_FIFO_OK;
}

int ntasi_agx_completion_fifo_pop(
    struct ntasi_agx_completion_fifo *fifo, uintptr_t expected_cookie)
{
    if (fifo == NULL || expected_cookie == (uintptr_t)0)
        return NTASI_AGX_COMPLETION_FIFO_ERR_ARGUMENT;
    if (fifo->count == 0)
        return NTASI_AGX_COMPLETION_FIFO_ERR_EMPTY;
    if (fifo->head >= NTASI_AGX_COMPLETION_FIFO_MAX ||
        fifo->entries[fifo->head] != expected_cookie)
        return NTASI_AGX_COMPLETION_FIFO_ERR_STALE;
    fifo->entries[fifo->head] = (uintptr_t)0;
    fifo->head = (fifo->head + 1u) % NTASI_AGX_COMPLETION_FIFO_MAX;
    fifo->count--;
    return NTASI_AGX_COMPLETION_FIFO_OK;
}

uint32_t ntasi_agx_completion_fifo_count(
    const struct ntasi_agx_completion_fifo *fifo)
{
    return fifo != NULL ? fifo->count : 0;
}
