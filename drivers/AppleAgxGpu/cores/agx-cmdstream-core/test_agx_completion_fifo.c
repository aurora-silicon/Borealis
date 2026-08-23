/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_completion_fifo.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

int main(void)
{
    struct ntasi_agx_completion_fifo fifo;
    uintptr_t cookie = 0;
    uint32_t i;

    ntasi_agx_completion_fifo_init(&fifo);
    check(ntasi_agx_completion_fifo_peek(&fifo, &cookie) ==
              NTASI_AGX_COMPLETION_FIFO_ERR_EMPTY,
          "empty queue is explicit");
    for (i = 0; i < NTASI_AGX_COMPLETION_FIFO_MAX; i++)
        check(ntasi_agx_completion_fifo_push(
                  &fifo, (uintptr_t)i + (uintptr_t)1) ==
                  NTASI_AGX_COMPLETION_FIFO_OK,
              "fill completion FIFO");
    check(ntasi_agx_completion_fifo_push(
              &fifo, (uintptr_t)999) ==
                  NTASI_AGX_COMPLETION_FIFO_ERR_FULL &&
              ntasi_agx_completion_fifo_count(&fifo) ==
                  NTASI_AGX_COMPLETION_FIFO_MAX,
          "full queue cannot evict an owner");
    for (i = 0; i < NTASI_AGX_COMPLETION_FIFO_MAX / 2u; i++) {
        check(ntasi_agx_completion_fifo_peek(&fifo, &cookie) ==
                  NTASI_AGX_COMPLETION_FIFO_OK &&
              cookie == (uintptr_t)i + (uintptr_t)1 &&
              ntasi_agx_completion_fifo_pop(&fifo, cookie + (uintptr_t)1) ==
                  NTASI_AGX_COMPLETION_FIFO_ERR_STALE &&
              ntasi_agx_completion_fifo_pop(&fifo, cookie) ==
                  NTASI_AGX_COMPLETION_FIFO_OK,
              "mismatch is atomic and FIFO order is exact");
    }
    for (i = 0; i < NTASI_AGX_COMPLETION_FIFO_MAX / 2u; i++)
        check(ntasi_agx_completion_fifo_push(
                  &fifo, (uintptr_t)1000 + (uintptr_t)i) ==
                  NTASI_AGX_COMPLETION_FIFO_OK,
              "tail wraps without replacing live entries");
    for (i = NTASI_AGX_COMPLETION_FIFO_MAX / 2u;
         i < NTASI_AGX_COMPLETION_FIFO_MAX; i++) {
        check(ntasi_agx_completion_fifo_peek(&fifo, &cookie) ==
                  NTASI_AGX_COMPLETION_FIFO_OK &&
              cookie == (uintptr_t)i + (uintptr_t)1 &&
              ntasi_agx_completion_fifo_pop(&fifo, cookie) ==
                  NTASI_AGX_COMPLETION_FIFO_OK,
              "drain original wrapped prefix");
    }
    for (i = 0; i < NTASI_AGX_COMPLETION_FIFO_MAX / 2u; i++) {
        check(ntasi_agx_completion_fifo_peek(&fifo, &cookie) ==
                  NTASI_AGX_COMPLETION_FIFO_OK &&
              cookie == (uintptr_t)1000 + (uintptr_t)i &&
              ntasi_agx_completion_fifo_pop(&fifo, cookie) ==
                  NTASI_AGX_COMPLETION_FIFO_OK,
              "drain wrapped suffix");
    }
    check(ntasi_agx_completion_fifo_count(&fifo) == 0,
          "all owners drained exactly once");
    printf("agx-completion-fifo: DPC/passive ownership order passed\n");
    return 0;
}
