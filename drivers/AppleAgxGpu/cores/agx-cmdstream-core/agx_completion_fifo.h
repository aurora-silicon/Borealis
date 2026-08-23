/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_COMPLETION_FIFO_H
#define NTASI_AGX_COMPLETION_FIFO_H

/* Allocation-free DPC -> passive retirement cookie queue. */

#include "agx_submission_owner.h"

#include <stdint.h>

#define NTASI_AGX_COMPLETION_FIFO_MAX NTASI_AGX_SUBMISSION_OWNER_MAX

enum ntasi_agx_completion_fifo_status {
    NTASI_AGX_COMPLETION_FIFO_OK = 0,
    NTASI_AGX_COMPLETION_FIFO_ERR_ARGUMENT = -1,
    NTASI_AGX_COMPLETION_FIFO_ERR_EMPTY = -2,
    NTASI_AGX_COMPLETION_FIFO_ERR_FULL = -3,
    NTASI_AGX_COMPLETION_FIFO_ERR_STALE = -4,
};

struct ntasi_agx_completion_fifo {
    uintptr_t entries[NTASI_AGX_COMPLETION_FIFO_MAX];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
};

void ntasi_agx_completion_fifo_init(
    struct ntasi_agx_completion_fifo *fifo);
int ntasi_agx_completion_fifo_push(
    struct ntasi_agx_completion_fifo *fifo, uintptr_t cookie);
int ntasi_agx_completion_fifo_peek(
    const struct ntasi_agx_completion_fifo *fifo, uintptr_t *out_cookie);
int ntasi_agx_completion_fifo_pop(
    struct ntasi_agx_completion_fifo *fifo, uintptr_t expected_cookie);
uint32_t ntasi_agx_completion_fifo_count(
    const struct ntasi_agx_completion_fifo *fifo);

#endif /* NTASI_AGX_COMPLETION_FIFO_H */
