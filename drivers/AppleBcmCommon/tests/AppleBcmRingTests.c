/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleBcmRing.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static void
TestInitializeRefusesBadArguments(void)
{
    APPLE_BCM_RING ring;
    uint8_t buffer[16];

    CHECK(AppleBcmRingInitialize(NULL, buffer, 4, 1) == 0,
          "a NULL ring is refused");
    CHECK(AppleBcmRingInitialize(&ring, NULL, 4, 1) == 0,
          "a NULL buffer is refused");
    CHECK(AppleBcmRingInitialize(&ring, buffer, 0, 1) == 0,
          "depth 0 is refused");
    CHECK(AppleBcmRingInitialize(&ring, buffer, 1, 1) == 0,
          "depth 1 is refused: with one slot kept empty it could hold "
          "nothing");
    CHECK(AppleBcmRingInitialize(&ring, buffer, 2, 0) == 0,
          "item size 0 is refused");
    CHECK(AppleBcmRingInitialize(&ring, buffer, 2, 1) == 1,
          "depth 2 is the documented minimum");
}

static void
TestEmptyAndFullAreDistinct(void)
{
    APPLE_BCM_RING ring;
    uint32_t buffer[4];
    uint16_t slot;

    CHECK(AppleBcmRingInitialize(&ring, buffer, 4, sizeof(uint32_t)) == 1,
          "initialize");
    CHECK(AppleBcmRingReadable(&ring) == 0, "a fresh ring is empty");
    CHECK(AppleBcmRingWritable(&ring) == 3,
          "one slot stays empty: depth 4 holds at most 3 items");
    CHECK(AppleBcmRingPeekRead(&ring) == NULL, "peek on empty returns NULL");
    CHECK(AppleBcmRingConsume(&ring) == 0, "consume on empty is refused");

    for (slot = 0; slot < 3; slot++)
        CHECK(AppleBcmRingReserveWrite(&ring) != NULL,
              "the first depth-1 reserves must succeed");
    CHECK(AppleBcmRingReadable(&ring) == 3, "readable equals items produced");
    CHECK(AppleBcmRingWritable(&ring) == 0, "the ring is now full");
    CHECK(AppleBcmRingReserveWrite(&ring) == NULL,
          "a full ring refuses the reserve rather than overwriting");

    CHECK(AppleBcmRingConsume(&ring) == 1, "consume drains one item");
    CHECK(AppleBcmRingWritable(&ring) == 1,
          "consuming one item makes exactly one slot writable again");
    CHECK(AppleBcmRingReserveWrite(&ring) != NULL,
          "the freed slot is reservable");
    CHECK(AppleBcmRingReserveWrite(&ring) == NULL, "and only that one");
}

static void
TestDepthTwoMinimum(void)
{
    APPLE_BCM_RING ring;
    uint8_t buffer[2];
    int cycle;

    CHECK(AppleBcmRingInitialize(&ring, buffer, 2, 1) == 1, "initialize");
    CHECK(AppleBcmRingWritable(&ring) == 1, "depth 2 holds exactly one item");

    /* Enough alternations to cross the wrap boundary several times. */
    for (cycle = 0; cycle < 7; cycle++) {
        uint8_t *slot = (uint8_t *)AppleBcmRingReserveWrite(&ring);
        const uint8_t *peek;

        CHECK(slot != NULL, "reserve into an empty depth-2 ring succeeds");
        if (slot == NULL)
            return;
        *slot = (uint8_t)cycle;
        CHECK(AppleBcmRingReserveWrite(&ring) == NULL,
              "a second reserve is refused: the ring is full at one item");
        peek = (const uint8_t *)AppleBcmRingPeekRead(&ring);
        CHECK(peek != NULL && *peek == (uint8_t)cycle,
              "peek returns the slot just filled");
        CHECK(AppleBcmRingConsume(&ring) == 1, "consume succeeds");
        CHECK(AppleBcmRingReadable(&ring) == 0, "the ring is empty again");
    }
}

static void
TestWrapAroundPreservesFifoOrder(void)
{
    /* Depth 5 is deliberately not a power of two: the % Depth wrap must not
     * assume a mask. Producer runs ahead of the consumer by up to 3, so the
     * indices cross the wrap boundary many times mid-stream. */
    APPLE_BCM_RING ring;
    uint32_t buffer[5];
    uint32_t produced = 0;
    uint32_t consumed = 0;

    CHECK(AppleBcmRingInitialize(&ring, buffer, 5, sizeof(uint32_t)) == 1,
          "initialize");

    while (consumed < 23) {
        while (produced < 23 && produced < consumed + 3 &&
               AppleBcmRingWritable(&ring) != 0) {
            uint32_t *slot = (uint32_t *)AppleBcmRingReserveWrite(&ring);

            CHECK(slot != NULL, "writable != 0 implies reserve succeeds");
            if (slot == NULL)
                return;
            *slot = produced++;
        }
        {
            const uint32_t *peek =
                (const uint32_t *)AppleBcmRingPeekRead(&ring);

            CHECK(peek != NULL, "items were produced, so peek must succeed");
            if (peek == NULL)
                return;
            CHECK(*peek == consumed,
                  "items come out in exactly the order they went in, across "
                  "every wrap of a non-power-of-two depth");
            CHECK(peek == (const uint32_t *)AppleBcmRingPeekRead(&ring),
                  "peek is idempotent until consume");
            CHECK(AppleBcmRingConsume(&ring) == 1, "consume succeeds");
            consumed++;
        }
    }
    CHECK(AppleBcmRingReadable(&ring) == 0,
          "producer and consumer agree the ring is empty at the end");
}

static void
TestIndicesProgressAndSlotAddressesCycle(void)
{
    APPLE_BCM_RING ring;
    uint64_t buffer[3];
    uint16_t step;

    CHECK(AppleBcmRingInitialize(&ring, buffer, 3, sizeof(uint64_t)) == 1,
          "initialize");

    for (step = 0; step < 9; step++) {
        uint16_t expected = (uint16_t)(step % 3);
        void *slot;

        CHECK(ring.Write == expected && ring.Read == expected,
              "lock-step produce/consume keeps both indices marching "
              "together modulo Depth");
        slot = AppleBcmRingReserveWrite(&ring);
        CHECK(slot == (uint8_t *)buffer + (size_t)expected * sizeof(uint64_t),
              "the reserved slot is the buffer slot the pre-advance Write "
              "named");
        CHECK(ring.Write == (uint16_t)((step + 1) % 3),
              "reserve advances Write by exactly one, wrapping at Depth");
        CHECK(AppleBcmRingPeekRead(&ring) == slot,
              "with one item queued, peek names the slot just reserved");
        CHECK(AppleBcmRingConsume(&ring) == 1, "consume succeeds");
        CHECK(ring.Read == (uint16_t)((step + 1) % 3),
              "consume advances Read by exactly one, wrapping at Depth");
    }
}

static void
TestBluetoothInboundQueueGeometry(void)
{
    /* Depth 33 is the exact non-power-of-two geometry Bluetooth uses for its
     * inbound queues (APPLE_BCM_BT_INBOUND_QUEUE_DEPTH: "usable = 32"). */
    APPLE_BCM_RING ring;
    uint8_t buffer[33 * 4];
    int round;

    CHECK(AppleBcmRingInitialize(&ring, buffer, 33, 4) == 1, "initialize");

    for (round = 0; round < 3; round++) {
        uint16_t count;

        for (count = 0; count < 32; count++)
            CHECK(AppleBcmRingReserveWrite(&ring) != NULL,
                  "all 32 usable slots fill");
        CHECK(AppleBcmRingWritable(&ring) == 0 &&
                  AppleBcmRingReserveWrite(&ring) == NULL,
              "the 33rd reserve is refused");
        for (count = 0; count < 32; count++)
            CHECK(AppleBcmRingConsume(&ring) == 1, "all 32 items drain");
        CHECK(AppleBcmRingReadable(&ring) == 0 &&
                  AppleBcmRingWritable(&ring) == 32,
              "a fully drained ring is empty with all 32 slots writable, "
              "every round, across the depth-33 wrap");
    }
}

int
main(void)
{
    TestInitializeRefusesBadArguments();
    TestEmptyAndFullAreDistinct();
    TestDepthTwoMinimum();
    TestWrapAroundPreservesFifoOrder();
    TestIndicesProgressAndSlotAddressesCycle();
    TestBluetoothInboundQueueGeometry();

    if (g_failures != 0) {
        fprintf(stderr, "AppleBcmRingTests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmRingTests: all tests passed\n");
    return 0;
}
