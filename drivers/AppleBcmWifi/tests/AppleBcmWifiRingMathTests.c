/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static void
TestReserveAndWrap(void)
{
    struct apple_bcm_wifi_ring_state state;
    uint16_t slot;
    int i;

    AppleBcmWifiRingStateInit(&state, 4, 40);
    /* A depth-4 ring can hold depth-1 == 3 outstanding entries before the
     * reserve/available accounting (matching brcmfmac's commonring.c)
     * reports full. */
    for (i = 0; i < 3; i++)
        CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1,
              "reserve succeeds within capacity");
    CHECK(state.write_index == 3, "write index advanced by 3");
    CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 0,
          "reserve fails once the ring reports full");
    CHECK(state.was_full == 1, "was_full latched on the failed reserve");

    /* The device consumes all 3 outstanding entries (read_index == 3,
     * matching the writer's current position); read_index now equals
     * write_index, so the ring is fully empty again and can accept a fresh
     * depth-1 == 3 writes, the first of which wraps write_index back to 0. */
    AppleBcmWifiRingObserveReadIndex(&state, 3);
    CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1 && slot == 3,
          "first reserve after catch-up reuses slot 3 and wraps write_index");
    CHECK(state.write_index == 0, "write index wrapped to 0");
    for (i = 0; i < 2; i++)
        CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1,
              "two more reserves succeed (3 total since the catch-up)");
    CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 0,
          "full again after 3 fresh outstanding writes since the catch-up");
}

static void
TestReadSideAndCompleteRead(void)
{
    struct apple_bcm_wifi_ring_state state;
    uint16_t slot;
    uint16_t first;
    uint16_t available;
    int i;

    AppleBcmWifiRingStateInit(&state, 8, 24);
    for (i = 0; i < 5; i++)
        CHECK(AppleBcmWifiRingReserveForWrite(&state, &slot) == 1,
              "reserve within an 8-deep ring");

    /* The read side observes the device's published write index (which
     * for a D2H ring is the device-owned counter, not this driver's own
     * write_index -- but since this state machine is shared here for the
     * test, use the same value to simulate "device wrote 5 entries"). */
    AppleBcmWifiRingObserveWriteIndex(&state, 5);
    available = AppleBcmWifiRingReadAvailable(&state, &first);
    CHECK(available == 5 && first == 0,
          "read side sees exactly the 5 written entries starting at 0");

    AppleBcmWifiRingCompleteRead(&state, 3);
    CHECK(state.read_index == 3, "read index advances by the consumed count");
    available = AppleBcmWifiRingReadAvailable(&state, &first);
    CHECK(available == 2 && first == 3,
          "remaining 2 entries reported starting at index 3");

    AppleBcmWifiRingCompleteRead(&state, 2);
    CHECK(state.read_index == 5, "read index catches up to write index");
    available = AppleBcmWifiRingReadAvailable(&state, &first);
    CHECK(available == 0, "nothing left to read once caught up");
}

static void
TestCompleteReadWraps(void)
{
    struct apple_bcm_wifi_ring_state state;

    AppleBcmWifiRingStateInit(&state, 4, 16);
    state.read_index = 2;
    AppleBcmWifiRingCompleteRead(&state, 3);
    CHECK(state.read_index == 1,
          "read index wraps modulo depth (2 + 3 - 4 == 1)");
}

static void
TestDegenerateInputsDoNotCrash(void)
{
    uint16_t slot;
    uint16_t first;

    CHECK(AppleBcmWifiRingReserveForWrite(NULL, &slot) == 0,
          "NULL state rejected by reserve");
    CHECK(AppleBcmWifiRingReadAvailable(NULL, &first) == 0,
          "NULL state rejected by read-available");
    AppleBcmWifiRingObserveReadIndex(NULL, 1); /* must not crash */
    AppleBcmWifiRingObserveWriteIndex(NULL, 1);
    AppleBcmWifiRingCompleteRead(NULL, 1);
}

/*
 * The host-memory (DMA) index buffer layout must reproduce
 * brcmf_pcie_init_ringbuffers()'s accumulation exactly (pcie.c:1437-1466):
 * h2d_w at 0, h2d_r at S*sz, d2h_w at 2*S*sz, d2h_r at 2*S*sz + C*sz,
 * total (S + C) * sz * 2 == the bufsz of pcie.c:1413-1414.
 */
static void
TestDmaIndexLayoutMatchesReference(void)
{
    struct apple_bcm_wifi_dma_index_layout layout;

    /* The measured geometry class: BCM4388-scale ring counts with the
     * 4-byte indices the live firmware advertises (flags 0x78010007:
     * bit16 SET, bit20 SHARED_DMA_2B_IDX clear). */
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 5, 4, &layout) == 1,
          "the 40/5/4 layout computes");
    CHECK(layout.h2d_write_offset == 0u, "h2d_w array starts the buffer");
    CHECK(layout.h2d_read_offset == 160u, "h2d_r at S*sz == 40*4");
    CHECK(layout.d2h_write_offset == 320u, "d2h_w at 2*S*sz");
    CHECK(layout.d2h_read_offset == 340u, "d2h_r at 2*S*sz + C*sz");
    CHECK(layout.total_size == 360u,
          "total == (S + C) * sz * 2, the reference bufsz");
    CHECK(layout.index_size == 4u, "index size carried through");

    /* The 2-byte variant (SHARED_DMA_2B_IDX set). */
    CHECK(AppleBcmWifiComputeDmaIndexLayout(3, 3, 2, &layout) == 1,
          "the minimal 3/3/2 layout computes");
    CHECK(layout.h2d_read_offset == 6u && layout.d2h_write_offset == 12u &&
              layout.d2h_read_offset == 18u && layout.total_size == 24u,
          "2-byte stride accumulates per the reference");

    /* The common-ring slots (class index * sz within each array) and the
     * first flow ring's slot (class index == H2D common count) must all
     * land inside the buffer -- the accessor's bounds check depends on it. */
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 5, 4, &layout) == 1,
          "recompute for the slot-bounds check");
    CHECK(layout.h2d_write_offset + 2u * 4u + 2u <= layout.total_size &&
              layout.d2h_read_offset + 2u * 4u + 2u <= layout.total_size,
          "every common-ring slot and the flow-ring slot fit the buffer");

    /* Refusals: bad index size, zero counts, and counts beyond the bound. */
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 5, 0, &layout) == 0,
          "index size 0 (TCM mode) is not a DMA layout");
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 5, 3, &layout) == 0,
          "index size 3 refused");
    CHECK(AppleBcmWifiComputeDmaIndexLayout(0, 5, 4, &layout) == 0,
          "zero submission rings refused");
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 0, 4, &layout) == 0,
          "zero completion rings refused");
    CHECK(AppleBcmWifiComputeDmaIndexLayout(1025, 5, 4, &layout) == 0,
          "submission count beyond 1024 refused");
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 1025, 4, &layout) == 0,
          "completion count beyond 1024 refused");
    CHECK(AppleBcmWifiComputeDmaIndexLayout(40, 5, 4, NULL) == 0,
          "NULL out refused");
}

int
main(void)
{
    TestReserveAndWrap();
    TestReadSideAndCompleteRead();
    TestCompleteReadWraps();
    TestDegenerateInputsDoNotCrash();
    TestDmaIndexLayoutMatchesReference();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiRingMathTests: all tests passed\n");
    return 0;
}
