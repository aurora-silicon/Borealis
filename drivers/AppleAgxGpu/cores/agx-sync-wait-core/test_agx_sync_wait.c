/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_sync_wait.h"

#include <stdio.h>
#include <stdlib.h>

static void
check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

int
main(void)
{
    struct ntasi_agx_sync_wait_registry registry;
    struct ntasi_agx_sync_wait_record record;
    uint64_t token[NTASI_AGX_SYNC_WAIT_MAX];
    uint64_t nanoseconds = 0;

    check(ntasi_agx_sync_wait_qpc_to_ns(
              UINT64_C(123456789), UINT64_C(10000000), &nanoseconds) ==
              NTASI_AGX_SYNC_WAIT_OK &&
              nanoseconds == UINT64_C(12345678900),
          "QPC scale preserves Mesa monotonic clock domain exactly");
    check(ntasi_agx_sync_wait_qpc_to_ns(
              UINT64_MAX, UINT64_C(1), &nanoseconds) ==
              NTASI_AGX_SYNC_WAIT_ERR_ARGUMENT,
          "QPC scale rejects overflow fail-closed");

    ntasi_agx_sync_wait_registry_init(&registry);
    check(ntasi_agx_sync_wait_count(&registry) == 0, "empty init");
    check(ntasi_agx_sync_wait_register(
              &registry, 7, (uintptr_t)0x1000,
              NTASI_AGX_SYNC_WAIT_TIMELINE, false, UINT64_MAX,
              &token[0]) ==
              NTASI_AGX_SYNC_WAIT_OK,
          "register timeline wait");
    check(token[0] != 0 && ntasi_agx_sync_wait_count(&registry) == 1,
          "first token is live");
    check(ntasi_agx_sync_wait_register(
              &registry, 7, (uintptr_t)0x2000,
              NTASI_AGX_SYNC_WAIT_BINARY, true, 42, &token[1]) ==
              NTASI_AGX_SYNC_WAIT_ERR_BUSY,
          "duplicate core waiter rejected");
    check(ntasi_agx_sync_wait_register(
              &registry, 8, (uintptr_t)0x1000,
              NTASI_AGX_SYNC_WAIT_BINARY, true, 42, &token[1]) ==
              NTASI_AGX_SYNC_WAIT_ERR_BUSY,
          "duplicate WDF request rejected");
    check(ntasi_agx_sync_wait_take_waiter(
              &registry, 7, token[0] + 1, (uintptr_t)0x1000,
              &record) == NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND,
          "stale service token cannot detach");
    check(ntasi_agx_sync_wait_take_request(
              &registry, (uintptr_t)0x1000, token[0], &record) ==
              NTASI_AGX_SYNC_WAIT_OK,
          "cancel path detaches exact request");
    check(record.waiter_id == 7 &&
              record.kind == NTASI_AGX_SYNC_WAIT_TIMELINE &&
              record.deadline_nsec == UINT64_MAX &&
              !record.wait_all && ntasi_agx_sync_wait_count(&registry) == 0,
          "cancel receives immutable ownership record");
    check(ntasi_agx_sync_wait_take_waiter(
              &registry, 7, token[0], (uintptr_t)0x1000,
              &record) == NTASI_AGX_SYNC_WAIT_ERR_NOT_FOUND,
          "terminal ownership transfers exactly once");
    check(ntasi_agx_sync_wait_register(
              &registry, 9, (uintptr_t)0x1001,
              NTASI_AGX_SYNC_WAIT_BINARY, false, 0, &token[0]) ==
              NTASI_AGX_SYNC_WAIT_OK,
          "absolute zero deadline registers for immediate service");
    check(ntasi_agx_sync_wait_peek(&registry, 0, &record) ==
              NTASI_AGX_SYNC_WAIT_OK && record.deadline_nsec == 0,
          "zero deadline is preserved exactly");
    check(ntasi_agx_sync_wait_take_request(
              &registry, (uintptr_t)0x1001, token[0], &record) ==
              NTASI_AGX_SYNC_WAIT_OK,
          "zero-deadline request detaches exactly once");

    for (uint32_t i = 0; i < NTASI_AGX_SYNC_WAIT_MAX; i++)
        check(ntasi_agx_sync_wait_register(
                  &registry, i + 1, (uintptr_t)(0x2000 + i),
                  NTASI_AGX_SYNC_WAIT_BINARY, true, i + 100,
                  &token[i]) ==
                  NTASI_AGX_SYNC_WAIT_OK,
              "fill bounded registry");
    check(ntasi_agx_sync_wait_register(
              &registry, 99, (uintptr_t)0x9000,
              NTASI_AGX_SYNC_WAIT_BINARY, false, 99, &token[0]) ==
              NTASI_AGX_SYNC_WAIT_ERR_NO_SPACE,
          "bounded registry refuses overflow");
    check(ntasi_agx_sync_wait_take_waiter(
              &registry, 17, token[16], (uintptr_t)(0x2000 + 16),
              &record) == NTASI_AGX_SYNC_WAIT_OK,
          "service detaches exact waiter");
    check(ntasi_agx_sync_wait_register(
              &registry, 99, (uintptr_t)0x9000,
              NTASI_AGX_SYNC_WAIT_TIMELINE, false, 99, &token[0]) ==
              NTASI_AGX_SYNC_WAIT_OK,
          "freed slot is reusable with fresh token");
    check(token[0] != record.token, "slot reuse cannot inherit stale token");

    puts("agx-sync-wait: bounded exact request ownership passed");
    return 0;
}
