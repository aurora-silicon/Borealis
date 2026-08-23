/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the Apple USB4 NHI ring codec.
 *
 * The point of these is the two register-layout facts that cannot be
 * discovered from the hardware without a boot, and whose failure modes are
 * silent: the 0x4000 stride (t8103 uses 0x20) and the TX-then-RX interrupt
 * ordering. Both are pinned against the MEASURED ADT numbers, so a change to
 * either has to argue with a real address rather than with a constant.
 */

#include "../AppleUsb4NhiCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failures;

#define CHECK(condition, ...)                                                                  \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("FAIL %s:%d: ", __func__, __LINE__);                                        \
            printf(__VA_ARGS__);                                                               \
            printf("\n");                                                                      \
            failures++;                                                                        \
        }                                                                                      \
    } while (0)

/* MEASURED from the live J414s ADT capture, SHA-256
 * 93d96b4a3ea736288278606b723f263361c6ae6c3d5c4f24f08f6f7a73f4b66e:
 *   /arm-io/acio1 reg[0] = 0x0b01f00000 size 0x100000   (NHI)
 *   /arm-io/acio1 reg[1] = 0x0b01db0000 size 0x30004    (PDF / ring IRQ)
 */
#define J414S_NHI_SIZE 0x100000u
#define J414S_PDF_SIZE 0x30004u

static void test_geometry_is_pinned_by_the_adt_window_sizes(void)
{
    CHECK(ntasi_usb4_nhi_validate_geometry(J414S_NHI_SIZE, J414S_PDF_SIZE,
                                           NTASI_USB4_RING_COUNT) == NTASI_USB4_NHI_OK,
          "the measured J414s windows must validate");

    /* The whole point: if someone "fixes" the stride to Linux's t8103 value,
     * 12 * 0x20 + 4 = 0x184, which is not what the ADT says. The identity
     * catches it here rather than at the third ring's control register. */
    const uint64_t t8103_style_pdf = NTASI_USB4_RING_COUNT * 0x20u + 4u;
    CHECK(ntasi_usb4_nhi_validate_geometry(J414S_NHI_SIZE, t8103_style_pdf,
                                           NTASI_USB4_RING_COUNT) ==
              NTASI_USB4_NHI_ERR_GEOMETRY,
          "a t8103-shaped PDF window must be refused on T6020");

    CHECK(ntasi_usb4_nhi_validate_geometry(0x1000u, J414S_PDF_SIZE, NTASI_USB4_RING_COUNT) ==
              NTASI_USB4_NHI_ERR_GEOMETRY,
          "an NHI window too small for the RX block must be refused");

    CHECK(ntasi_usb4_nhi_validate_geometry(J414S_NHI_SIZE, J414S_PDF_SIZE, 0) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "zero rings is an argument error, not a geometry one");
    CHECK(ntasi_usb4_nhi_validate_geometry(J414S_NHI_SIZE, J414S_PDF_SIZE,
                                           NTASI_USB4_RING_COUNT + 1u) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "more rings than the part has is an argument error");
}

static void test_ring_offsets_use_the_t6020_stride(void)
{
    uint32_t offset = 0;

    CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_TX, 0, &offset) == NTASI_USB4_NHI_OK &&
              offset == 0x10000u,
          "TX ring 0 is at 0x10000, got %#x", offset);
    CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_RX, 0, &offset) == NTASI_USB4_NHI_OK &&
              offset == 0x80000u,
          "RX ring 0 is at 0x80000, got %#x", offset);

    /* Ring 0 is identical under both strides -- which is exactly why a wrong
     * stride would appear to work. Ring 1 is the first one that separates
     * them: 0x14000 (T6020) versus 0x10020 (t8103). */
    CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_TX, 1, &offset) == NTASI_USB4_NHI_OK &&
              offset == 0x14000u,
          "TX ring 1 must be 0x14000 (0x4000 stride), got %#x", offset);
    CHECK(offset != 0x10020u, "TX ring 1 must NOT be the t8103 packed offset");

    CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_RX, 11, &offset) == NTASI_USB4_NHI_OK &&
              offset == 0x80000u + 11u * 0x4000u,
          "RX ring 11 offset, got %#x", offset);

    CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_TX, NTASI_USB4_RING_COUNT, &offset) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "a ring past the end must be refused");
    CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_TX, 0, NULL) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "a NULL out-parameter must be refused");
}

static void test_every_ring_lands_inside_the_measured_windows(void)
{
    /* A stride that is too large fits the identity check but can still run off
     * the end of the NHI window. Walk every ring and prove it does not. */
    for (uint32_t ring = 0; ring < NTASI_USB4_RING_COUNT; ring++) {
        uint32_t tx = 0, rx = 0, pdf = 0;
        CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_TX, ring, &tx) == NTASI_USB4_NHI_OK,
              "TX ring %u offset", ring);
        CHECK(ntasi_usb4_nhi_ring_offset(NTASI_USB4_RING_RX, ring, &rx) == NTASI_USB4_NHI_OK,
              "RX ring %u offset", ring);
        CHECK(ntasi_usb4_nhi_pdf_offset(NTASI_USB4_RING_TX, ring, &pdf) == NTASI_USB4_NHI_OK,
              "PDF ring %u offset", ring);

        CHECK(tx + NTASI_USB4_TX_DISABLE_DONE + 4u <= J414S_NHI_SIZE,
              "TX ring %u register block escapes the NHI window", ring);
        CHECK(rx + NTASI_USB4_TX_DISABLE_DONE + 4u <= J414S_NHI_SIZE,
              "RX ring %u register block escapes the NHI window", ring);
        /* TX and RX blocks must not overlap each other. */
        CHECK(tx + NTASI_USB4_RING_STRIDE <= NTASI_USB4_RX_RING_BASE,
              "TX ring %u overlaps the RX block", ring);
    }
}

static void test_interrupt_indices_are_tx_then_rx(void)
{
    uint32_t index = 0;

    /* MEASURED: /arm-io/acio1 `interrupts` is 0x58c..0x597 then 0x580..0x58b,
     * i.e. twelve TX followed by twelve RX. Getting this backwards routes
     * every completion to the wrong handler -- and both halves would still
     * fire, so it would look like a subtle corruption rather than a mis-wire. */
    CHECK(ntasi_usb4_nhi_irq_index(NTASI_USB4_RING_TX, 0, 12, &index) == NTASI_USB4_NHI_OK &&
              index == 0,
          "TX ring 0 is interrupt 0, got %u", index);
    CHECK(ntasi_usb4_nhi_irq_index(NTASI_USB4_RING_TX, 11, 12, &index) == NTASI_USB4_NHI_OK &&
              index == 11,
          "TX ring 11 is interrupt 11, got %u", index);
    CHECK(ntasi_usb4_nhi_irq_index(NTASI_USB4_RING_RX, 0, 12, &index) == NTASI_USB4_NHI_OK &&
              index == 12,
          "RX ring 0 is interrupt 12, got %u", index);
    CHECK(ntasi_usb4_nhi_irq_index(NTASI_USB4_RING_RX, 11, 12, &index) == NTASI_USB4_NHI_OK &&
              index == 23,
          "RX ring 11 is interrupt 23, got %u", index);

    CHECK(ntasi_usb4_nhi_irq_index(NTASI_USB4_RING_TX, 12, 12, &index) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "a ring at the count must be refused");

    /* Every index must be distinct -- a mapping that collides is worse than
     * one that is merely wrong, because two rings then share a handler. */
    bool seen[NTASI_USB4_IRQ_COUNT];
    memset(seen, 0, sizeof(seen));
    for (uint32_t ring = 0; ring < 12; ring++) {
        for (int dir = 0; dir < 2; dir++) {
            uint32_t i = 0;
            CHECK(ntasi_usb4_nhi_irq_index((enum ntasi_usb4_ring_direction)dir, ring, 12, &i) ==
                      NTASI_USB4_NHI_OK,
                  "irq index dir=%d ring=%u", dir, ring);
            CHECK(i < NTASI_USB4_IRQ_COUNT, "index %u out of range", i);
            CHECK(!seen[i], "interrupt index %u is claimed twice", i);
            seen[i] = true;
        }
    }
    for (uint32_t i = 0; i < NTASI_USB4_IRQ_COUNT; i++)
        CHECK(seen[i], "interrupt index %u is claimed by no ring", i);
}

static void test_irq_bits_match_the_indices(void)
{
    uint32_t mask = 0;
    CHECK(ntasi_usb4_nhi_irq_bit(NTASI_USB4_RING_TX, 0, 12, &mask) == NTASI_USB4_NHI_OK &&
              mask == 1u,
          "TX ring 0 bit, got %#x", mask);
    CHECK(ntasi_usb4_nhi_irq_bit(NTASI_USB4_RING_RX, 11, 12, &mask) == NTASI_USB4_NHI_OK &&
              mask == (1u << 23),
          "RX ring 11 bit, got %#x", mask);

    /* All 24 lines must fit one 32-bit register, which is what lets the shell
     * use a single enable/status pair. */
    CHECK(ntasi_usb4_nhi_irq_bit(NTASI_USB4_RING_RX, NTASI_USB4_RING_COUNT - 1u,
                                 NTASI_USB4_RING_COUNT, &mask) == NTASI_USB4_NHI_OK &&
              mask != 0,
          "the highest ring must still fit a 32-bit mask");
}

static void test_control_and_pdf_register_values(void)
{
    uint32_t value = 0;

    CHECK(ntasi_usb4_nhi_control_value(NTASI_USB4_RING_TX, false, &value) ==
              NTASI_USB4_NHI_OK &&
              value == NTASI_USB4_RING_ENABLE,
          "TX enable, got %#x", value);
    CHECK(ntasi_usb4_nhi_control_value(NTASI_USB4_RING_RX, true, &value) ==
              NTASI_USB4_NHI_OK &&
              value == (NTASI_USB4_RING_ENABLE | NTASI_USB4_RX_RAW_MODE),
          "RX raw enable, got %#x", value);
    /* RAW is RX-only. Its TX meaning is undocumented, so setting it there is
     * refused rather than passed through as a harmless extra bit. */
    CHECK(ntasi_usb4_nhi_control_value(NTASI_USB4_RING_TX, true, &value) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "RAW mode on a TX ring must be refused");

    CHECK(ntasi_usb4_nhi_rx_pdf_value(NTASI_USB4_RING_RX, 0xffff, 0xffff, &value) ==
              NTASI_USB4_NHI_OK &&
              value == 0xffffffffu,
          "promiscuous PDF masks, got %#x", value);
    CHECK(ntasi_usb4_nhi_rx_pdf_value(NTASI_USB4_RING_RX, 0x0020, 0x0008, &value) ==
              NTASI_USB4_NHI_OK &&
              value == 0x00200008u,
          "SOF in the high half, EOF in the low half, got %#x", value);
    /* +0x14 on a TX ring is the shared-buffer credit allocation, not a filter.
     * Writing a PDF mask there would silently reprogram credits. */
    CHECK(ntasi_usb4_nhi_rx_pdf_value(NTASI_USB4_RING_TX, 0xffff, 0xffff, &value) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "a PDF filter must never be written to a TX ring");
}

static void test_descriptor_seed_and_parse_round_trip(void)
{
    struct ntasi_usb4_descriptor descriptor;

    CHECK(ntasi_usb4_nhi_seed_tx(&descriptor, 0x1234000ull, 0x40u,
                                 NTASI_USB4_PDF_CONFIG_READ) == NTASI_USB4_NHI_OK,
          "seed a TX descriptor");
    CHECK(descriptor.address == 0x1234000ull, "TX address");
    CHECK((descriptor.metadata & 0xfffu) == 0x40u, "TX length");
    CHECK(((descriptor.metadata >> 12) & 0xfu) == NTASI_USB4_PDF_CONFIG_READ, "TX EOF PDF");
    CHECK((descriptor.metadata & NTASI_USB4_DESC_SW_SEED) != 0, "TX software seed bit");

    CHECK(ntasi_usb4_nhi_seed_tx(&descriptor, 0, 0, NTASI_USB4_PDF_CONFIG_READ) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "a zero-length TX frame must be refused");
    CHECK(ntasi_usb4_nhi_seed_tx(&descriptor, 0, 0x1000u, NTASI_USB4_PDF_CONFIG_READ) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "a length past the 12-bit field must be refused");
    CHECK(ntasi_usb4_nhi_seed_tx(&descriptor, 0, 0x40u, 0x10u) == NTASI_USB4_NHI_ERR_ARGUMENT,
          "a PDF past the 4-bit field must be refused");

    CHECK(ntasi_usb4_nhi_seed_rx(&descriptor, 0x5678000ull, NTASI_USB4_CONTROL_FRAME_SIZE) ==
              NTASI_USB4_NHI_OK,
          "seed an RX descriptor");
    /* A posted buffer must not look complete. Getting this wrong makes the
     * driver consume uninitialised memory on the very first poll. */
    CHECK(!ntasi_usb4_nhi_descriptor_complete(&descriptor),
          "a freshly posted RX buffer must not report complete");

    uint32_t length = 0;
    uint8_t pdf = 0;
    bool complete = true;
    CHECK(ntasi_usb4_nhi_parse_rx(&descriptor, NTASI_USB4_CONTROL_FRAME_SIZE, &length, &pdf,
                                  &complete) == NTASI_USB4_NHI_OK,
          "parse an untouched RX descriptor");
    CHECK(!complete, "untouched descriptor is not complete");

    /* Now simulate the hardware writeback. */
    descriptor.metadata =
        NTASI_USB4_DESC_COMPLETE | (NTASI_USB4_PDF_EVENT << 12) | 0x20u;
    CHECK(ntasi_usb4_nhi_parse_rx(&descriptor, NTASI_USB4_CONTROL_FRAME_SIZE, &length, &pdf,
                                  &complete) == NTASI_USB4_NHI_OK,
          "parse a completed RX descriptor");
    CHECK(complete, "completed descriptor reports complete");
    CHECK(length == 0x20u, "RX length, got %#x", length);
    CHECK(pdf == NTASI_USB4_PDF_EVENT, "RX PDF, got %u", pdf);
}

static void test_an_overlong_frame_is_refused_rather_than_clamped(void)
{
    struct ntasi_usb4_descriptor descriptor = {
        .address = 0,
        /* Hardware claims 0x800 bytes into a 0x100-byte buffer. */
        .metadata = NTASI_USB4_DESC_COMPLETE | (NTASI_USB4_PDF_CONFIG_READ << 12) | 0x800u,
        .reserved = 0,
    };
    uint32_t length = 0xdeadu;
    uint8_t pdf = 0;
    bool complete = false;

    CHECK(ntasi_usb4_nhi_parse_rx(&descriptor, NTASI_USB4_CONTROL_FRAME_SIZE, &length, &pdf,
                                  &complete) == NTASI_USB4_NHI_ERR_RANGE,
          "a frame longer than its buffer must be a RANGE error");
    /* Clamping to the capacity would be the tempting fix and the wrong one:
     * the caller would then parse a truncated frame as if it were whole. The
     * length is zeroed so a caller that ignores the return value reads
     * nothing rather than reading someone else's memory. */
    CHECK(length == 0, "the length must be zeroed on refusal, got %#x", length);
}

static void test_doorbell_carries_index_and_geometry(void)
{
    uint32_t offset = 0, value = 0;

    CHECK(ntasi_usb4_nhi_doorbell(NTASI_USB4_RING_RX, NTASI_USB4_CONTROL_RING, 5,
                                  NTASI_USB4_CONTROL_RING_SIZE, &offset,
                                  &value) == NTASI_USB4_NHI_OK,
          "control ring doorbell");
    CHECK(offset == NTASI_USB4_RX_RING_BASE + NTASI_USB4_RING_SIZE, "doorbell offset %#x",
          offset);
    /* Both fields, every time: the register holds the producer index AND the
     * ring size, so writing only the index would zero the geometry. */
    CHECK(value == ((5u << 16) | NTASI_USB4_CONTROL_RING_SIZE), "doorbell value %#x", value);

    CHECK(ntasi_usb4_nhi_doorbell(NTASI_USB4_RING_RX, 0, NTASI_USB4_CONTROL_RING_SIZE,
                                  NTASI_USB4_CONTROL_RING_SIZE, &offset, &value) ==
              NTASI_USB4_NHI_ERR_ARGUMENT,
          "an index at the ring size must be refused");
}

int main(void)
{
    test_geometry_is_pinned_by_the_adt_window_sizes();
    test_ring_offsets_use_the_t6020_stride();
    test_every_ring_lands_inside_the_measured_windows();
    test_interrupt_indices_are_tx_then_rx();
    test_irq_bits_match_the_indices();
    test_control_and_pdf_register_values();
    test_descriptor_seed_and_parse_round_trip();
    test_an_overlong_frame_is_refused_rather_than_clamped();
    test_doorbell_carries_index_and_geometry();

    if (failures) {
        printf("Apple USB4 NHI core tests: %u FAILURE(S)\n", failures);
        return EXIT_FAILURE;
    }
    printf("Apple USB4 NHI core tests: PASS\n");
    return EXIT_SUCCESS;
}
