/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_ring.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void fixture(struct ntasi_agx_queue_reservation *reservation,
                    struct ntasi_agx_submission_materialized *materialized)
{
    memset(reservation, 0, sizeof(*reservation));
    memset(materialized, 0, sizeof(*materialized));
    reservation->token = 0x1122334455667788ull;
    reservation->queue_id = 7;
    reservation->queue_generation = 3;
    reservation->pipe_mask = NTASI_AGX_QUEUE_PIPE_VERTEX_BIT |
                             NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT;
    reservation->new_pipe_mask = NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT;
    reservation->event_slot[0] = 4;
    reservation->event_slot[1] = NTASI_AGX_QUEUE_NO_SLOT;
    reservation->event_slot[2] = 9;
    reservation->command_count[0] = 2;
    reservation->event_count[0] = 1;
    reservation->start_wptr[0] = NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u;
    reservation->end_wptr[0] = 1;
    reservation->command_count[2] = 1;
    reservation->event_count[2] = 1;
    reservation->start_wptr[2] = 19;
    reservation->end_wptr[2] = 20;
    materialized->ring_count[0] = 2;
    materialized->ring_dva[0][0] = UINT64_C(0xffffffa000008000);
    materialized->ring_dva[0][1] = UINT64_C(0xffffffa000010000);
    materialized->ring_count[2] = 1;
    materialized->ring_dva[2][0] = UINT64_C(0xffffffa000018000);
}

static void test_compose_wrap(void)
{
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_submission_materialized materialized;
    struct ntasi_agx_submission_shadow_ring *shadow = malloc(sizeof(*shadow));

    check(shadow != NULL, "allocate shadow");
    fixture(&reservation, &materialized);
    memset(shadow, 0xa5, sizeof(*shadow));
    check(ntasi_agx_submission_shadow_ring_compose(
              &reservation, &materialized,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT, shadow) ==
              NTASI_AGX_SUBMISSION_RING_OK,
          "compose valid wrapped spans");
    check(shadow->token == reservation.token && shadow->queue_id == 7 &&
              shadow->queue_generation == 3 &&
              shadow->pipe_mask == reservation.pipe_mask,
          "copy reservation identity");
    check(shadow->count[0] == 2 &&
              shadow->entries[0][0].ring_index ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u &&
              shadow->entries[0][1].ring_index == 0 &&
              shadow->entries[0][1].work_dva ==
                  materialized.ring_dva[0][1] &&
              shadow->end_wptr[0] == 1,
          "compose vertex wrap exactly");
    check(shadow->count[1] == 0 && shadow->end_wptr[1] == 0 &&
              shadow->entries[1][0].work_dva == 0 &&
              shadow->count[2] == 1 &&
              shadow->entries[2][0].ring_index == 19 &&
              shadow->entries[2][0].work_dva ==
                  materialized.ring_dva[2][0],
          "zero unused pipe and compose compute span");
    free(shadow);
}

static void test_failures_are_atomic(void)
{
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_submission_materialized materialized;
    struct ntasi_agx_submission_shadow_ring *shadow = malloc(sizeof(*shadow));
    struct ntasi_agx_submission_shadow_ring *before = malloc(sizeof(*before));

    check(shadow != NULL && before != NULL, "allocate atomicity shadows");
    fixture(&reservation, &materialized);
    memset(shadow, 0x5a, sizeof(*shadow));
    memcpy(before, shadow, sizeof(*shadow));

    reservation.end_wptr[0] = 2;
    check(ntasi_agx_submission_shadow_ring_compose(
              &reservation, &materialized,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT, shadow) ==
              NTASI_AGX_SUBMISSION_RING_ERR_RESERVATION &&
              memcmp(shadow, before, sizeof(*shadow)) == 0,
          "bad end pointer leaves output unchanged");
    fixture(&reservation, &materialized);
    materialized.ring_count[0] = 1;
    check(ntasi_agx_submission_shadow_ring_compose(
              &reservation, &materialized,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT, shadow) ==
              NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED &&
              memcmp(shadow, before, sizeof(*shadow)) == 0,
          "count mismatch leaves output unchanged");
    fixture(&reservation, &materialized);
    materialized.ring_dva[0][1]++;
    check(ntasi_agx_submission_shadow_ring_compose(
              &reservation, &materialized,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT, shadow) ==
              NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED &&
              memcmp(shadow, before, sizeof(*shadow)) == 0,
          "unaligned DVA leaves output unchanged");
    fixture(&reservation, &materialized);
    materialized.ring_dva[1][0] = UINT64_C(0x8000);
    check(ntasi_agx_submission_shadow_ring_compose(
              &reservation, &materialized,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT, shadow) ==
              NTASI_AGX_SUBMISSION_RING_ERR_MATERIALIZED &&
              memcmp(shadow, before, sizeof(*shadow)) == 0,
          "unused pipe payload leaves output unchanged");
    fixture(&reservation, &materialized);
    check(ntasi_agx_submission_shadow_ring_compose(
              &reservation, &materialized,
              NTASI_AGX_G14X_WQ_ENTRY_COUNT - 1u, shadow) ==
              NTASI_AGX_SUBMISSION_RING_ERR_ARGUMENT &&
              memcmp(shadow, before, sizeof(*shadow)) == 0,
          "noncanonical ring geometry leaves output unchanged");

    free(before);
    free(shadow);
}

int main(void)
{
    test_compose_wrap();
    test_failures_are_atomic();
    printf("agx-submission-ring: shadow-only wrapped spans passed\n");
    return 0;
}
