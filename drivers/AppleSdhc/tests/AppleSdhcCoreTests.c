/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the raw-interrupt-descriptor rewrite policy.
 *
 * The lists are built byte by byte rather than through wdm.h's structures, so
 * these tests pin the ON-DISK layout the driver actually walks -- if the
 * mirrored offsets in AppleSdhcCore.h ever drift from wdm.h, the C_ASSERTs in
 * AppleSdhc.h fail the driver build and these tests keep describing the shape
 * that was intended.
 */
#include "../AppleSdhcCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-sdhc: FAIL: %s\n", what);
        exit(1);
    }
}

/* ==========================================================================
 * CM_RESOURCE_LIST builder
 * ========================================================================== */

#define LIST_CAPACITY 512u

struct builder {
    uint8_t bytes[LIST_CAPACITY];
    size_t length;
    size_t full_count_offset;
    size_t partial_count_offset;
};

static void put_u16(struct builder *b, uint16_t value)
{
    check(b->length + 2u <= LIST_CAPACITY, "builder overflow (u16)");
    b->bytes[b->length++] = (uint8_t)(value & 0xffu);
    b->bytes[b->length++] = (uint8_t)(value >> 8);
}

static void put_u32(struct builder *b, uint32_t value)
{
    check(b->length + 4u <= LIST_CAPACITY, "builder overflow (u32)");
    b->bytes[b->length++] = (uint8_t)(value & 0xffu);
    b->bytes[b->length++] = (uint8_t)((value >> 8) & 0xffu);
    b->bytes[b->length++] = (uint8_t)((value >> 16) & 0xffu);
    b->bytes[b->length++] = (uint8_t)((value >> 24) & 0xffu);
}

static void put_u64(struct builder *b, uint64_t value)
{
    put_u32(b, (uint32_t)(value & 0xffffffffu));
    put_u32(b, (uint32_t)(value >> 32));
}

/* CM_RESOURCE_LIST { ULONG Count; CM_FULL_RESOURCE_DESCRIPTOR List[]; } */
static void begin_list(struct builder *b, uint32_t full_count)
{
    memset(b, 0, sizeof(*b));
    b->full_count_offset = b->length;
    put_u32(b, full_count);
}

/*
 * CM_FULL_RESOURCE_DESCRIPTOR { INTERFACE_TYPE; ULONG BusNumber;
 *   CM_PARTIAL_RESOURCE_LIST { USHORT Version; USHORT Revision; ULONG Count;
 *                              CM_PARTIAL_RESOURCE_DESCRIPTOR[]; } }
 */
static void begin_full(struct builder *b, uint32_t bus, uint32_t partial_count)
{
    put_u32(b, 5u); /* InterfaceType = PCIBus */
    put_u32(b, bus);
    put_u16(b, 1u); /* Version */
    put_u16(b, 1u); /* Revision */
    b->partial_count_offset = b->length;
    put_u32(b, partial_count);
}

/* Exactly 20 bytes: Type, ShareDisposition, Flags, then a 16-byte union. */
static size_t put_memory_descriptor(struct builder *b, uint64_t start,
                                    uint32_t length)
{
    size_t offset = b->length;

    b->bytes[b->length++] = 3u; /* CmResourceTypeMemory */
    b->bytes[b->length++] = 3u; /* CmResourceShareDeviceExclusive */
    put_u16(b, 0u);
    put_u64(b, start);
    put_u32(b, length);
    put_u32(b, 0u); /* pad to 20 */
    check(b->length - offset == NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE,
          "memory descriptor is 20 bytes");
    return offset;
}

/*
 * One interrupt descriptor.  `first_ushort` is the field this whole driver is
 * about: u.Interrupt.Level for a line resource, u.MessageInterrupt.Raw.Group
 * for a message one.
 */
static size_t put_interrupt_descriptor(struct builder *b, uint16_t flags,
                                       uint16_t first_ushort,
                                       uint16_t second_ushort, uint32_t vector,
                                       uint64_t affinity)
{
    size_t offset = b->length;

    b->bytes[b->length++] = 2u; /* CmResourceTypeInterrupt */
    b->bytes[b->length++] = 1u; /* CmResourceShareDeviceExclusive */
    put_u16(b, flags);
    put_u16(b, first_ushort);
    put_u16(b, second_ushort);
    put_u32(b, vector);
    put_u64(b, affinity);
    check(b->length - offset == NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE,
          "interrupt descriptor is 20 bytes");
    return offset;
}

static uint16_t peek_u16(const struct builder *b, size_t offset)
{
    return (uint16_t)((uint16_t)b->bytes[offset] |
                      (uint16_t)((uint16_t)b->bytes[offset + 1u] << 8));
}

static uint64_t peek_u64(const struct builder *b, size_t offset)
{
    uint64_t value = 0u;
    unsigned index;

    for (index = 0u; index < 8u; ++index)
        value |= (uint64_t)b->bytes[offset + index] << (index * 8u);
    return value;
}

/*
 * The affinity a ten-core M2 Pro's arbiter hands out when the devnode carries
 * DevicePolicy = 3 (or none): every processor in group 0.  This exact shape is
 * what makes IntPartIsInterruptSteerable answer TRUE and the machine bugcheck
 * 0xA0 -- see AppleSdhcCore.h.
 */
#define ALL_TEN_CORES 0x3ffull

/*
 * The live J414s shape: one memory BAR plus the single MSI message PnP
 * granted.  boot-agw-head.log:1019 records the requirement as
 * PREFERRED/LATCHED|MESSAGE with vectors=[0xfffffffe,0xfffffffe], i.e. one
 * message; the granted descriptor is CM_RESOURCE_INTERRUPT_MESSAGE with
 * Raw.Group == 0 on this single-processor-group machine.
 */
static size_t build_j414s_list(struct builder *b)
{
    size_t interrupt_offset;

    begin_list(b, 1u);
    begin_full(b, 2u, 2u);
    (void)put_memory_descriptor(b, 0xc2100000ull, 0x1000u);
    interrupt_offset = put_interrupt_descriptor(
        b,
        (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), /* MESSAGE|LATCHED */
        0u,      /* Raw.Group -- zero, and the whole bug */
        1u,      /* Raw.MessageCount */
        0x69Au,  /* Raw.Vector */
        0x1ull); /* Raw.Affinity */
    return interrupt_offset;
}

/* ==========================================================================
 * Tests
 * ========================================================================== */

/* message-with-zero-group -> rewritten */
static void test_message_with_zero_group_is_rewritten(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    size_t interrupt_offset = build_j414s_list(&b);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_REWRITE,
          "MESSAGE descriptor with Group 0 is the rewrite case");
    check(ntasi_sdhc_decision_rewrites(plan.decision),
          "REWRITE is the only decision that authorises a write");
    check(plan.descriptor_offset == interrupt_offset,
          "plan points at the interrupt descriptor, not the memory one");
    check(plan.group_offset ==
              interrupt_offset + NTASI_SDHC_DESCRIPTOR_UNION_OFFSET,
          "the rewritten USHORT is at the union offset");
    check(plan.original_group == 0u, "original Group recorded as 0");
    check(plan.flags == (NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
          "descriptor Flags recorded verbatim");

    /* The first descriptor of the list is the BAR; sdbus latches the second. */
    check(interrupt_offset ==
              NTASI_SDHC_RESOURCE_LIST_FIRST_FULL_OFFSET + 16u +
                  NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE,
          "interrupt descriptor sits where the on-disk layout says it does");

    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_OK,
          "apply succeeds");
    check(peek_u16(&b, plan.group_offset) == NTASI_SDHC_GROUP_SENTINEL,
          "the sentinel landed in the raw Group field");

    /* Nothing else in the descriptor moved -- least of all Flags. */
    check(b.bytes[interrupt_offset] == 2u, "Type untouched");
    check(peek_u16(&b, interrupt_offset + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET) ==
              (NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
          "Flags untouched");
    check(peek_u16(&b, plan.group_offset + 2u) == 1u,
          "Raw.MessageCount untouched");

    check(ntasi_sdhc_revert_group_rewrite(b.bytes, b.length, &plan,
                                          NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_OK,
          "revert succeeds");
    check(peek_u16(&b, plan.group_offset) == 0u,
          "revert restores the original Group");

    /* A second revert must be a no-op refusal, not a double write. */
    check(ntasi_sdhc_revert_group_rewrite(b.bytes, b.length, &plan,
                                          NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "revert refuses when the sentinel is not there");
}

/* message-with-nonzero -> untouched */
static void test_message_with_nonzero_group_is_untouched(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    size_t interrupt_offset;
    uint8_t before[LIST_CAPACITY];

    begin_list(&b, 1u);
    begin_full(&b, 2u, 1u);
    interrupt_offset = put_interrupt_descriptor(
        &b, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 3u, 1u, 0x69Au,
        0x1ull);
    memcpy(before, b.bytes, b.length);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_GROUP_ALREADY_SET,
          "a non-zero Group needs no help");
    check(!ntasi_sdhc_decision_rewrites(plan.decision), "no write authorised");
    check(plan.original_group == 3u, "the existing Group is reported");
    check(plan.descriptor_offset == interrupt_offset, "descriptor located");

    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses a non-REWRITE plan");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");
}

/* line-based -> untouched */
static void test_line_based_is_untouched(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    uint8_t before[LIST_CAPACITY];

    begin_list(&b, 1u);
    begin_full(&b, 2u, 1u);
    /*
     * No CM_RESOURCE_INTERRUPT_MESSAGE: the same two bytes are now
     * u.Interrupt.Level, a live GSIV.  Overwriting it would break a
     * working interrupt, which is why this is a hard stop and not a
     * "harmless" write.
     */
    (void)put_interrupt_descriptor(&b, 0x0001u /* LATCHED only */, 1344u, 0u,
                                   1344u, 0x1ull);
    memcpy(before, b.bytes, b.length);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_LINE_BASED,
          "a line-based interrupt is never rewritten");
    check(!ntasi_sdhc_decision_rewrites(plan.decision), "no write authorised");
    check(plan.original_group == 1344u, "the GSIV is reported, not clobbered");
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses a line-based plan");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");

    /* A line-based descriptor whose Level is somehow zero is still refused. */
    begin_list(&b, 1u);
    begin_full(&b, 2u, 1u);
    (void)put_interrupt_descriptor(&b, 0x0000u, 0u, 0u, 0u, 0x1ull);
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_LINE_BASED,
          "MESSAGE is required, a zero field is not sufficient");
}

/* wrong resource type -> untouched */
static void test_non_interrupt_resources_are_untouched(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    uint8_t before[LIST_CAPACITY];

    begin_list(&b, 1u);
    begin_full(&b, 2u, 2u);
    (void)put_memory_descriptor(&b, 0xc2100000ull, 0x1000u);
    (void)put_memory_descriptor(&b, 0xc2101000ull, 0x1000u);
    memcpy(before, b.bytes, b.length);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_NO_INTERRUPT,
          "a list with no interrupt yields nothing to do");
    check(plan.descriptor_offset == 0u && plan.group_offset == 0u,
          "no offsets are published when nothing was found");
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");
}

/* empty list -> untouched */
static void test_empty_and_absent_lists_are_untouched(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;

    check(ntasi_sdhc_plan_group_rewrite(NULL, 0u, &plan) ==
              NTASI_SDHC_DECISION_ABSENT,
          "a NULL AllocatedResources is ABSENT");
    check(plan.descriptor_offset == 0u && plan.group_offset == 0u &&
              plan.flags == 0u && plan.original_group == 0u,
          "the plan is fully initialised even on the NULL path");
    check(ntasi_sdhc_apply_group_rewrite(NULL, 0u, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_ARGUMENT,
          "apply refuses a NULL buffer");

    /* Count == 0. */
    begin_list(&b, 0u);
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_EMPTY,
          "Count == 0 is EMPTY");

    /* One full descriptor granting no partial descriptors. */
    begin_list(&b, 1u);
    begin_full(&b, 2u, 0u);
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_EMPTY,
          "a full descriptor with no partials is EMPTY");
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses");
}

/* sdbus latches the FIRST interrupt descriptor; so must the plan. */
static void test_first_interrupt_wins(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    size_t first;

    begin_list(&b, 1u);
    begin_full(&b, 2u, 2u);
    first = put_interrupt_descriptor(&b, 0x0001u, 1344u, 0u, 1344u, 0x1ull);
    (void)put_interrupt_descriptor(
        &b, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0u, 1u, 0x69Au,
        0x1ull);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_LINE_BASED,
          "a later MESSAGE descriptor is not a second chance");
    check(plan.descriptor_offset == first, "the first interrupt is the one");
}

/* The walk must cross CM_FULL_RESOURCE_DESCRIPTOR boundaries correctly. */
static void test_interrupt_in_a_later_full_descriptor(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    size_t interrupt_offset;

    begin_list(&b, 2u);
    begin_full(&b, 2u, 1u);
    (void)put_memory_descriptor(&b, 0xc2100000ull, 0x1000u);
    begin_full(&b, 2u, 1u);
    interrupt_offset = put_interrupt_descriptor(
        &b, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0u, 1u, 0x69Au,
        0x1ull);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_REWRITE,
          "the second full descriptor's interrupt is found");
    check(plan.descriptor_offset == interrupt_offset,
          "full-descriptor stride is 16 + 20 * Count");
}

/* Anything the buffer cannot actually contain must be refused, not guessed. */
static void test_malformed_lists_are_refused(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    size_t interrupt_offset;

    /* Truncated: Count claims a descriptor the buffer does not hold. */
    (void)build_j414s_list(&b);
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length - 1u, &plan) ==
              NTASI_SDHC_DECISION_MALFORMED,
          "a descriptor running past the buffer is MALFORMED");

    /* Fewer than four bytes: not even a Count. */
    begin_list(&b, 1u);
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, 3u, &plan) ==
              NTASI_SDHC_DECISION_MALFORMED,
          "a truncated Count is MALFORMED");

    /* Absurd counts are capped rather than walked. */
    interrupt_offset = build_j414s_list(&b);
    (void)interrupt_offset;
    b.bytes[b.full_count_offset] = 0xffu;
    b.bytes[b.full_count_offset + 1u] = 0xffu;
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_MALFORMED,
          "an absurd full-descriptor Count is MALFORMED");

    (void)build_j414s_list(&b);
    b.bytes[b.partial_count_offset] = 0xffu;
    b.bytes[b.partial_count_offset + 1u] = 0xffu;
    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_MALFORMED,
          "an absurd partial-descriptor Count is MALFORMED");

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, NULL) ==
              NTASI_SDHC_DECISION_MALFORMED,
          "a NULL plan is refused without dereferencing it");
}

/*
 * Plan and apply are two steps, so apply must re-validate.  This is what
 * makes it safe for the driver to keep a plan across the START IRP.
 */
static void test_apply_revalidates_the_buffer(void)
{
    struct builder b;
    struct ntasi_sdhc_rewrite_plan plan;
    struct ntasi_sdhc_rewrite_plan tampered;
    size_t interrupt_offset = build_j414s_list(&b);

    check(ntasi_sdhc_plan_group_rewrite(b.bytes, b.length, &plan) ==
              NTASI_SDHC_DECISION_REWRITE,
          "baseline plan");

    /* Type changed under us. */
    b.bytes[interrupt_offset] = 3u;
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when Type changed");
    b.bytes[interrupt_offset] = 2u;

    /* MESSAGE cleared under us. */
    b.bytes[interrupt_offset + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET] = 0x01u;
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when MESSAGE was cleared");
    b.bytes[interrupt_offset + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET] =
        (uint8_t)((NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u) & 0xffu);

    /* Somebody else already wrote the field. */
    b.bytes[plan.group_offset] = 7u;
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when the field is no longer zero");
    b.bytes[plan.group_offset] = 0u;

    /* A zero sentinel would be a silent no-op; refuse it explicitly. */
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan, 0u) ==
              NTASI_SDHC_ERR_ARGUMENT,
          "a zero sentinel is refused");

    /* A plan whose offsets were corrupted must not be honoured. */
    tampered = plan;
    tampered.group_offset = plan.descriptor_offset;
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &tampered,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan whose group offset is not descriptor+4 is refused");

    tampered = plan;
    tampered.descriptor_offset = b.length;
    tampered.group_offset = b.length + NTASI_SDHC_DESCRIPTOR_UNION_OFFSET;
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &tampered,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan pointing past the buffer is refused");

    /* And the untampered plan still works, so nothing above wrote anything. */
    check(peek_u16(&b, plan.group_offset) == 0u, "no stray write happened");
    check(ntasi_sdhc_apply_group_rewrite(b.bytes, b.length, &plan,
                                         NTASI_SDHC_GROUP_SENTINEL) ==
              NTASI_SDHC_OK,
          "the valid plan still applies");
}

/* The sentinel must be non-zero, or the whole exercise is pointless. */
static void test_sentinel_is_non_zero(void)
{
    check(NTASI_SDHC_GROUP_SENTINEL != 0u,
          "the sentinel must be non-zero to clear sdbus.sys' gate");
    check(NTASI_SDHC_GROUP_SENTINEL <= 0xffffu,
          "the sentinel must fit the USHORT it is written into");
}

/* ==========================================================================
 * TRANSLATED affinity: the 0xA0 INTERNAL_POWER_ERROR
 *
 * The kernel rule these tests encode, read out of ntoskrnl 10.0.26100
 * (IntPartIsInterruptSteerable, rva 0x454b38):
 *
 *     Steerable = (Group == 0) && (Mask == every processor in group 0)
 *
 * and a steerable interrupt this platform's HAL cannot retarget is a fatal
 * KeBugCheckEx(0xA0, 0x4001, 0x102, line, STATUS_NOT_SUPPORTED).  So the one
 * property that has to hold is: after the filter runs, the mask sdbus hands
 * IoConnectInterruptEx is a PROPER SUBSET of whatever the machine's processor
 * set is.  A single bit is a proper subset of every possible processor set, so
 * that is what these tests demand -- exactly one bit, drawn from the granted
 * mask.  Nothing here needs to know the core count, which is the point.
 * ========================================================================== */

/*
 * The live J414s translated shape: one memory BAR plus the granted message,
 * whose Affinity covers all ten cores.
 */
static size_t build_j414s_translated_list(struct builder *b, uint64_t affinity)
{
    size_t interrupt_offset;

    begin_list(b, 1u);
    begin_full(b, 2u, 2u);
    (void)put_memory_descriptor(b, 0xc2100000ull, 0x1000u);
    interrupt_offset = put_interrupt_descriptor(
        b, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
        0x0005u,  /* Translated.Level -- an IRQL, not the raw Group */
        0u,       /* Translated.Group -- zero on a single-group machine */
        0x69Au,   /* Translated.Vector */
        affinity);
    return interrupt_offset;
}

/* all-processors -> narrowed to exactly one, then restored */
static void test_all_processor_affinity_is_pinned(void)
{
    struct builder b;
    struct ntasi_sdhc_affinity_plan plan;
    size_t interrupt_offset = build_j414s_translated_list(&b, ALL_TEN_CORES);

    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_PIN,
          "an all-processors mask is the 0xA0 shape and must be narrowed");
    check(ntasi_sdhc_affinity_decision_pins(plan.decision),
          "PIN is the only decision that authorises a write");
    check(plan.descriptor_offset == interrupt_offset,
          "plan points at the interrupt descriptor, not the memory one");
    check(plan.affinity_offset ==
              interrupt_offset + NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET,
          "the rewritten KAFFINITY is at union offset 8");
    check(plan.original_affinity == ALL_TEN_CORES, "original mask recorded");
    check(plan.group == 0u, "processor group recorded");

    /* The single property the kernel actually tests. */
    check(plan.pinned_affinity != 0u, "the pinned mask targets a processor");
    check((plan.pinned_affinity & (plan.pinned_affinity - 1u)) == 0u,
          "the pinned mask names EXACTLY ONE processor");
    check((plan.pinned_affinity & plan.original_affinity) ==
              plan.pinned_affinity,
          "the pinned processor is one PnP actually granted");
    check(plan.pinned_affinity != plan.original_affinity,
          "the pinned mask is a PROPER subset -- otherwise nothing changed");

    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_OK,
          "apply succeeds");
    check(peek_u64(&b, plan.affinity_offset) == plan.pinned_affinity,
          "the narrowed mask landed in the translated Affinity field");
    check(peek_u64(&b, plan.affinity_offset) != ALL_TEN_CORES,
          "the all-processors mask is gone: this is the whole fix");

    /* Nothing else in the descriptor moved. */
    check(b.bytes[interrupt_offset] == 2u, "Type untouched");
    check(peek_u16(&b, interrupt_offset + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET) ==
              (NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
          "Flags untouched");
    check(peek_u16(&b, interrupt_offset + NTASI_SDHC_DESCRIPTOR_UNION_OFFSET) ==
              0x0005u,
          "Translated.Level untouched -- sdbus uses it as the connect IRQL");
    check(peek_u16(&b, interrupt_offset + NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET) ==
              0u,
          "Translated.Group untouched");
    check(peek_u16(&b, interrupt_offset +
                          NTASI_SDHC_DESCRIPTOR_UNION_OFFSET + 4u) == 0x69Au,
          "Translated.Vector untouched -- it is the interrupt itself");

    /* And the 8 bytes after the affinity are the end of the descriptor. */
    check(plan.affinity_offset + NTASI_SDHC_DESCRIPTOR_AFFINITY_SIZE ==
              interrupt_offset + NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE,
          "the KAFFINITY is the last 8 bytes of the 20-byte descriptor");

    check(ntasi_sdhc_revert_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_OK,
          "revert succeeds");
    check(peek_u64(&b, plan.affinity_offset) == ALL_TEN_CORES,
          "revert restores the granted mask");

    /* A second revert must be a no-op refusal, not a double write. */
    check(ntasi_sdhc_revert_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "revert refuses when the pinned mask is not there");
    /* And a second apply is refused too. */
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_OK,
          "apply is idempotent from the restored state");
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when the field is already narrowed");
}

/* The narrowing must work for any granted mask, not just the ten-core one. */
static void test_pinned_mask_is_always_one_granted_processor(void)
{
    static const uint64_t masks[] = {
        0x3ull,                /* two cores */
        0x6ull,                /* two cores, none of them CPU 0 */
        0xfull,                /* four cores */
        0x3ffull,              /* J414s: ten cores */
        0xffffffffull,         /* thirty-two */
        0x8000000000000001ull, /* the extremes of a 64-bit KAFFINITY */
        0xffffffffffffffffull, /* every processor a group can hold */
    };
    size_t index;

    for (index = 0u; index < sizeof(masks) / sizeof(masks[0]); ++index) {
        struct builder b;
        struct ntasi_sdhc_affinity_plan plan;
        uint64_t mask = masks[index];

        (void)build_j414s_translated_list(&b, mask);
        check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
                  NTASI_SDHC_AFFINITY_PIN,
              "every multi-processor mask is narrowed");
        check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
                  NTASI_SDHC_OK,
              "apply succeeds for every multi-processor mask");
        check((peek_u64(&b, plan.affinity_offset) &
               (peek_u64(&b, plan.affinity_offset) - 1u)) == 0u,
              "the written mask names exactly one processor");
        check(peek_u64(&b, plan.affinity_offset) != 0u,
              "the written mask is not empty");
        check((peek_u64(&b, plan.affinity_offset) & mask) ==
                  peek_u64(&b, plan.affinity_offset),
              "the written processor was granted");
        check(peek_u64(&b, plan.affinity_offset) != mask,
              "the written mask is a proper subset of the granted one");
        check(ntasi_sdhc_revert_affinity_pin(b.bytes, b.length, &plan) ==
                  NTASI_SDHC_OK,
              "revert succeeds for every multi-processor mask");
        check(peek_u64(&b, plan.affinity_offset) == mask,
              "revert restores the granted mask exactly");
    }
}

/* Already one processor -> nothing to do, nothing written. */
static void test_single_processor_affinity_is_untouched(void)
{
    struct builder b;
    struct ntasi_sdhc_affinity_plan plan;
    uint8_t before[LIST_CAPACITY];

    /*
     * What the arbiter produces when AppleSdhc.inx's
     * DevicePolicy = IrqPolicyOneCloseProcessor lands: the mask is already a
     * proper subset, IntPartIsInterruptSteerable already answers FALSE, and
     * the driver must not write.
     */
    (void)build_j414s_translated_list(&b, 0x4ull);
    memcpy(before, b.bytes, b.length);

    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_ALREADY_PINNED,
          "a single-processor mask needs no help");
    check(!ntasi_sdhc_affinity_decision_pins(plan.decision),
          "no write authorised");
    check(plan.original_affinity == 0x4ull, "the existing mask is reported");
    check(plan.pinned_affinity == 0u,
          "no replacement mask is published when none is needed");
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses a non-PIN plan");
    check(ntasi_sdhc_revert_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "revert refuses a non-PIN plan");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");
}

/* Shapes this filter has no evidence about are forwarded untouched. */
static void test_affinity_refusals(void)
{
    struct builder b;
    struct ntasi_sdhc_affinity_plan plan;
    uint8_t before[LIST_CAPACITY];

    /*
     * A non-zero processor group.  IntPartIsInterruptSteerable already answers
     * FALSE on its first test, so there is nothing to fix, and this driver was
     * never reasoned about on a multi-group machine.
     */
    begin_list(&b, 1u);
    begin_full(&b, 2u, 1u);
    (void)put_interrupt_descriptor(
        &b, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0x0005u, 1u,
        0x69Au, ALL_TEN_CORES);
    memcpy(before, b.bytes, b.length);
    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_FOREIGN_GROUP,
          "a non-zero processor group is declined, not guessed at");
    check(plan.group == 1u, "the group is reported");
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses a foreign group");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");

    /* An empty mask: there is no processor to pin to. */
    (void)build_j414s_translated_list(&b, 0ull);
    memcpy(before, b.bytes, b.length);
    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_NO_TARGET,
          "a zero mask has no processor to pin to");
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses an empty mask");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");

    /* No interrupt at all. */
    begin_list(&b, 1u);
    begin_full(&b, 2u, 1u);
    (void)put_memory_descriptor(&b, 0xc2100000ull, 0x1000u);
    memcpy(before, b.bytes, b.length);
    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_NO_INTERRUPT,
          "a list with no interrupt yields nothing to do");
    check(plan.descriptor_offset == 0u && plan.affinity_offset == 0u,
          "no offsets are published when nothing was found");
    check(memcmp(before, b.bytes, b.length) == 0, "buffer untouched");

    /* NULL / empty / malformed, same discipline as the raw planner. */
    check(ntasi_sdhc_plan_affinity_pin(NULL, 0u, &plan) ==
              NTASI_SDHC_AFFINITY_ABSENT,
          "a NULL AllocatedResourcesTranslated is ABSENT");
    check(plan.descriptor_offset == 0u && plan.affinity_offset == 0u &&
              plan.flags == 0u && plan.group == 0u &&
              plan.original_affinity == 0u && plan.pinned_affinity == 0u,
          "the plan is fully initialised even on the NULL path");
    check(ntasi_sdhc_apply_affinity_pin(NULL, 0u, &plan) ==
              NTASI_SDHC_ERR_ARGUMENT,
          "apply refuses a NULL buffer");
    begin_list(&b, 0u);
    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_EMPTY,
          "Count == 0 is EMPTY");
    (void)build_j414s_translated_list(&b, ALL_TEN_CORES);
    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length - 1u, &plan) ==
              NTASI_SDHC_AFFINITY_MALFORMED,
          "a descriptor running past the buffer is MALFORMED");
    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, NULL) ==
              NTASI_SDHC_AFFINITY_MALFORMED,
          "a NULL plan is refused without dereferencing it");
}

/* Plan and apply are two steps, so apply must re-validate. */
static void test_affinity_apply_revalidates_the_buffer(void)
{
    struct builder b;
    struct ntasi_sdhc_affinity_plan plan;
    struct ntasi_sdhc_affinity_plan tampered;
    size_t interrupt_offset = build_j414s_translated_list(&b, ALL_TEN_CORES);

    check(ntasi_sdhc_plan_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_AFFINITY_PIN,
          "baseline plan");

    /* Type changed under us. */
    b.bytes[interrupt_offset] = 3u;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when Type changed");
    b.bytes[interrupt_offset] = 2u;

    /* Flags changed under us. */
    b.bytes[interrupt_offset + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET] = 0x01u;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when Flags changed");
    b.bytes[interrupt_offset + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET] =
        (uint8_t)((NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u) & 0xffu);

    /* The group moved to a second group under us. */
    b.bytes[interrupt_offset + NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET] = 1u;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when the processor group changed");
    b.bytes[interrupt_offset + NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET] = 0u;

    /* Somebody else already narrowed the mask. */
    b.bytes[plan.affinity_offset] = 0x08u;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_ERR_REFUSED,
          "apply refuses when the mask is no longer what was planned");
    b.bytes[plan.affinity_offset] = (uint8_t)(ALL_TEN_CORES & 0xffull);

    /* A plan whose offsets were corrupted must not be honoured. */
    tampered = plan;
    tampered.affinity_offset = plan.descriptor_offset;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &tampered) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan whose affinity offset is not descriptor+12 is refused");

    tampered = plan;
    tampered.descriptor_offset = b.length;
    tampered.affinity_offset =
        b.length + NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &tampered) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan pointing past the buffer is refused");

    /*
     * A tampered plan must never be able to WIDEN the mask or move the
     * interrupt to a processor PnP did not grant.  Those are the two ways this
     * write could do real damage, so both are re-derived, not trusted.
     */
    tampered = plan;
    tampered.pinned_affinity = ALL_TEN_CORES;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &tampered) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan naming more than one processor is refused");

    tampered = plan;
    tampered.pinned_affinity = 0x10000ull; /* a core that was never granted */
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &tampered) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan naming an ungranted processor is refused");

    tampered = plan;
    tampered.pinned_affinity = 0u;
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &tampered) ==
              NTASI_SDHC_ERR_REFUSED,
          "a plan naming no processor is refused");

    /* And the untampered plan still works, so nothing above wrote anything. */
    check(peek_u64(&b, plan.affinity_offset) == ALL_TEN_CORES,
          "no stray write happened");
    check(ntasi_sdhc_apply_affinity_pin(b.bytes, b.length, &plan) ==
              NTASI_SDHC_OK,
          "the valid plan still applies");
}

/*
 * Both policies must latch the SAME descriptor, because sdbus copies the raw
 * one to devext+0x2c8 and the translated one to devext+0x2dc from the same
 * index.  A filter that rewrote the group of one descriptor and the affinity
 * of another would fix nothing and break something.
 */
static void test_both_policies_latch_the_same_descriptor(void)
{
    struct builder raw;
    struct builder translated;
    struct ntasi_sdhc_rewrite_plan group_plan;
    struct ntasi_sdhc_affinity_plan affinity_plan;

    /* Two interrupts; sdbus latches the first, so both policies must too. */
    begin_list(&raw, 1u);
    begin_full(&raw, 2u, 3u);
    (void)put_memory_descriptor(&raw, 0xc2100000ull, 0x1000u);
    (void)put_interrupt_descriptor(
        &raw, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0u, 1u,
        0x69Au, ALL_TEN_CORES);
    (void)put_interrupt_descriptor(
        &raw, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0u, 1u,
        0x69Bu, ALL_TEN_CORES);

    begin_list(&translated, 1u);
    begin_full(&translated, 2u, 3u);
    (void)put_memory_descriptor(&translated, 0xc2100000ull, 0x1000u);
    (void)put_interrupt_descriptor(
        &translated, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
        0x0005u, 0u, 0x69Au, ALL_TEN_CORES);
    (void)put_interrupt_descriptor(
        &translated, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
        0x0005u, 0u, 0x69Bu, ALL_TEN_CORES);

    check(ntasi_sdhc_plan_group_rewrite(raw.bytes, raw.length, &group_plan) ==
              NTASI_SDHC_DECISION_REWRITE,
          "raw planner finds the first interrupt");
    check(ntasi_sdhc_plan_affinity_pin(translated.bytes, translated.length,
                                       &affinity_plan) ==
              NTASI_SDHC_AFFINITY_PIN,
          "translated planner finds the first interrupt");
    check(group_plan.descriptor_offset == affinity_plan.descriptor_offset,
          "both policies latch the same descriptor index");
}

/* ==========================================================================
 * Read-only observation, which is what the telemetry record publishes
 * ========================================================================== */

static void test_descriptor_view_decodes_both_halves(void)
{
    struct builder list;
    struct ntasi_sdhc_descriptor_view view;
    size_t memory_offset;
    size_t interrupt_offset;

    begin_list(&list, 1u);
    begin_full(&list, 2u, 2u);
    memory_offset = put_memory_descriptor(&list, 0xc2100000ull, 0x1000u);
    interrupt_offset = put_interrupt_descriptor(
        &list, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0x000bu,
        0x0001u, 0x0b00u, 0x200ull);

    check(ntasi_sdhc_read_interrupt_view(list.bytes, list.length,
                                         interrupt_offset, &view),
          "the interrupt descriptor decodes");
    check(view.flags == (NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u),
          "view carries the descriptor Flags");
    /*
     * Both USHORTs are published raw and unlabelled on purpose: the same two
     * bytes are Raw.Group/Raw.MessageCount to the kernel and
     * Interrupt.Level/Interrupt.Group to a line-based consumer, and that
     * aliasing is the whole bug this driver works around.  A decoder applies
     * whichever reading it wants; the driver refuses to choose.
     */
    check(view.union_first == 0x000bu, "union+0 is published raw");
    check(view.union_second == 0x0001u, "union+2 is published raw");
    check(view.vector == 0x0b00u, "union+4 is the vector");
    check(view.affinity == 0x200ull, "union+8 is the affinity");

    /* A non-interrupt offset must be refused rather than mis-decoded. */
    memset(&view, 0xa5, sizeof(view));
    check(!ntasi_sdhc_read_interrupt_view(list.bytes, list.length,
                                          memory_offset, &view),
          "a memory descriptor is not decoded as an interrupt");
    check(view.flags == 0u && view.vector == 0u && view.affinity == 0u,
          "a refused view is zeroed rather than left stale");

    /* And an offset past the buffer must be refused, not read. */
    check(!ntasi_sdhc_read_interrupt_view(list.bytes, list.length,
                                          list.length + 4u, &view),
          "an out-of-bounds offset is refused");
}

static void test_memory_aperture_is_located(void)
{
    struct builder list;
    uint64_t base = 0xdeadbeefull;
    uint32_t length = 0xdeadu;

    /* The interrupt comes FIRST, so a walk that stopped at the first
     * descriptor of any type would miss the aperture entirely. */
    begin_list(&list, 1u);
    begin_full(&list, 2u, 2u);
    (void)put_interrupt_descriptor(
        &list, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0u, 1u,
        0xfffffffcu, 0u);
    (void)put_memory_descriptor(&list, 0xc2100000ull, 0x1000u);

    check(ntasi_sdhc_find_memory_aperture(list.bytes, list.length, &base,
                                          &length),
          "the SDHCI aperture is found behind an interrupt descriptor");
    check(base == 0xc2100000ull, "aperture base is u.Memory.Start");
    check(length == 0x1000u, "aperture length is u.Memory.Length");

    /* A list with no memory descriptor reports nothing and zeroes both. */
    begin_list(&list, 1u);
    begin_full(&list, 2u, 1u);
    (void)put_interrupt_descriptor(
        &list, (uint16_t)(NTASI_SDHC_INTERRUPT_MESSAGE | 0x0001u), 0u, 1u,
        0xfffffffcu, 0u);
    base = 0xdeadbeefull;
    length = 0xdeadu;
    check(!ntasi_sdhc_find_memory_aperture(list.bytes, list.length, &base,
                                           &length),
          "a list with no memory descriptor reports none");
    check(base == 0u && length == 0u, "both outputs are zeroed on failure");

    /* NULL is a list shape, not a crash. */
    check(!ntasi_sdhc_find_memory_aperture(NULL, 0u, &base, &length),
          "an absent list reports no aperture");
}

/* ==========================================================================
 * The fail-closed ladder
 *
 * These are the tests that would have caught 0.6.0.0.  Every branch is
 * exercised for BOTH answers, because on this platform a refusal that should
 * have happened and did not is a stalled CPU, not a wrong return value.
 * ========================================================================== */

#define GL9755 0x975517a0u

static void test_liveness_refuses_a_function_that_is_not_answering(void)
{
    /* All-ones is what a completing root complex returns for an Unsupported
     * Request.  On this fabric the read may not return at all -- which is
     * precisely why the FIRST read is the only one this classifier lets the
     * driver make before it has an answer. */
    check(ntasi_sdhc_classify_liveness(0xffffffffu, 0xffffffffu, 0u, 0u, 0u,
                                       0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE,
          "all-ones vendor id is a dead function");
    check(ntasi_sdhc_classify_liveness(0x0000ffffu, 0u, 0u, 0u, 0u, 0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE,
          "vendor id 0xffff is a dead function");
    check(ntasi_sdhc_classify_liveness(0x97550000u, 0u, 0u, 0u, 0u, 0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE,
          "vendor id 0 is a dead function");
    /* A live vendor id with an all-ones command/status is still nothing. */
    check(ntasi_sdhc_classify_liveness(GL9755, 0xffffffffu, 0u, 0u, 0u, 0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE,
          "all-ones command/status is a dead function");

    check(!ntasi_sdhc_liveness_permits_config(
              (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE),
          "a dead function permits no config access");
    check(!ntasi_sdhc_liveness_permits_aperture(
              (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE),
          "a dead function permits no aperture access");
}

static void test_liveness_refuses_a_foreign_function(void)
{
    /*
     * PECONF at 0x44 is a Genesys vendor register.  Writing it into another
     * vendor's function is not a diagnostic, it is damage -- so a live
     * function that is not the GL9755 is refused for CONFIG as well as for
     * the aperture.
     */
    check(ntasi_sdhc_classify_liveness(0x975517a1u, 0x00100006u, 0u, 0u,
                                       0x2000u, 1) ==
              (uint32_t)NTASI_SDHC_LIVENESS_WRONG_FUNCTION,
          "a different device id is a foreign function");
    check(ntasi_sdhc_classify_liveness(0x975514e4u, 0x00100006u, 0u, 0u,
                                       0x2000u, 1) ==
              (uint32_t)NTASI_SDHC_LIVENESS_WRONG_FUNCTION,
          "a different vendor id is a foreign function");
    check(!ntasi_sdhc_liveness_permits_config(
              (uint32_t)NTASI_SDHC_LIVENESS_WRONG_FUNCTION),
          "a foreign function permits no config access");
    check(!ntasi_sdhc_liveness_permits_aperture(
              (uint32_t)NTASI_SDHC_LIVENESS_WRONG_FUNCTION),
          "a foreign function permits no aperture access");
}

static void test_liveness_refuses_a_down_link(void)
{
    /* Link Status readable and Data Link Layer Link Active clear. */
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0xc2100000u,
                                       0xc2100000u, 0x0000u, 1) ==
              (uint32_t)NTASI_SDHC_LIVENESS_LINK_DOWN,
          "link active clear is a down link");
    check(!ntasi_sdhc_liveness_permits_config(
              (uint32_t)NTASI_SDHC_LIVENESS_LINK_DOWN),
          "a down link permits no config access");

    /*
     * ...but a link status that could NOT be read is not evidence either way.
     * Treating "no PCI Express capability" as "link down" would refuse a
     * perfectly live function; treating it as "link up" would be the mistake
     * this whole ladder exists to prevent.  It is neither: the other rungs
     * decide.
     */
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0xc2100000u,
                                       0xc2100000u, 0x0000u, 0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_OK,
          "an unreadable link status is not evidence of a down link");
}

static void test_link_status_is_only_evidence_when_the_part_reports_it(void)
{
    /*
     * THE 0.7.0.0 MISDIAGNOSIS, PINNED.
     *
     * A capture taken with NtasiSdhcProbeConfigSpace=1 and a physical adapter
     * inserted reported liveness = 4 (LINK_DOWN), config_link_status = 0x1012,
     * config_pcie_cap_offset = 0x80, hardware_access_flags = 7,
     * config_probe_status = 3.  It was read as "the GL9755 is not on the bus"
     * -- but ntasi_sdhc_classify_liveness() cannot even REACH the link rung
     * unless config 0x00 came back as exactly 0x975517a0, which cannot happen
     * over a link that is not in DL_Active.  0x1012 decodes as current speed
     * 5.0 GT/s, negotiated width x1 (precisely what pci-bridge1's ADT declares
     * via expected-link-speed = 2 on a one-lane port), Slot Clock
     * Configuration set, DL Link Active clear -- and DL Link Active is the one
     * bit an Endpoint is allowed to hardwire to zero.
     *
     * So the bit is evidence only when Link Capabilities bit 20 says the
     * function implements it.
     */
    check(!ntasi_sdhc_link_status_is_evidence(0x0003ac12u),
          "DL Link Active Reporting Capable clear: link status is not evidence");
    check(ntasi_sdhc_link_status_is_evidence(0x0013ac12u),
          "DL Link Active Reporting Capable set: link status is evidence");
    check(!ntasi_sdhc_link_status_is_evidence(0u),
          "a zero Link Capabilities dword reports nothing");
    /* An unsupported request the root complex completed is not a capability. */
    check(!ntasi_sdhc_link_status_is_evidence(0xffffffffu),
          "an all-ones Link Capabilities dword is refused, not believed");

    /*
     * The whole point: with the gate applied, the measured sample is OK and
     * the PECONF repair -- the actual fix for sdbus's 0xC00000A3 -- is allowed
     * to run.  Without it the same sample is LINK_DOWN and everything after it
     * is refused.
     */
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0xc2100000u,
                                       0xc2100000u, 0x1012u,
                                       ntasi_sdhc_link_status_is_evidence(
                                           0x0003ac12u)
                                           ? 1
                                           : 0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_OK,
          "the measured 0x1012 sample on a non-reporting part is OK");
    check(ntasi_sdhc_liveness_permits_config(ntasi_sdhc_classify_liveness(
              GL9755, 0x00100006u, 0xc2100000u, 0xc2100000u, 0x1012u, 0)),
          "...and therefore permits the PECONF card-detect repair");

    /*
     * ...and the gate cannot mask a real failure.  A part that DOES report
     * DL_Active and reports it clear is still LINK_DOWN, exactly as before.
     */
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0xc2100000u,
                                       0xc2100000u, 0x0012u,
                                       ntasi_sdhc_link_status_is_evidence(
                                           0x0013ac12u)
                                           ? 1
                                           : 0) ==
              (uint32_t)NTASI_SDHC_LIVENESS_LINK_DOWN,
          "a reporting part with DL_Active clear is still a down link");
}

static void test_liveness_separates_config_from_aperture(void)
{
    /*
     * THE DISTINCTION THAT MAKES THE PECONF REPAIR STILL POSSIBLE.  Memory
     * decode off and BARs reverted both describe the BAR, not the function:
     * config space still answers, so the card-detect polarity can still be
     * repaired in exactly the states where touching the aperture would be
     * fatal.
     */
    uint32_t decode_off = ntasi_sdhc_classify_liveness(
        GL9755, 0x00100000u, 0xc2100000u, 0xc2100000u, 0x2000u, 1);
    uint32_t bar_lost = ntasi_sdhc_classify_liveness(
        GL9755, 0x00100006u, 0x00000000u, 0xc2100000u, 0x2000u, 1);

    check(decode_off == (uint32_t)NTASI_SDHC_LIVENESS_MEMORY_DISABLED,
          "memory space enable clear is MEMORY_DISABLED");
    check(bar_lost == (uint32_t)NTASI_SDHC_LIVENESS_BAR_LOST,
          "a BAR that no longer reads back the assigned base is BAR_LOST");
    check(ntasi_sdhc_liveness_permits_config(decode_off) &&
              ntasi_sdhc_liveness_permits_config(bar_lost),
          "config space still answers with the BAR out of action");
    check(!ntasi_sdhc_liveness_permits_aperture(decode_off) &&
              !ntasi_sdhc_liveness_permits_aperture(bar_lost),
          "the aperture is refused with the BAR out of action");

    /* An expected base of 0 means "the caller does not know", so no compare. */
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0u, 0u, 0x2000u,
                                       1) == (uint32_t)NTASI_SDHC_LIVENESS_OK,
          "an unknown expected BAR skips the comparison");
    /* The low four bits are BAR attribute bits, not address. */
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0xc2100004u,
                                       0xc2100000u, 0x2000u, 1) ==
              (uint32_t)NTASI_SDHC_LIVENESS_OK,
          "BAR attribute bits are masked out of the comparison");
}

static void test_liveness_target_abort_is_fail_closed(void)
{
    /*
     * Signaled Target Abort means this function has ALREADY refused a
     * transaction addressed to it.  Unlike every other latched status bit it
     * is fail-closed, because the second attempt is the one that does not
     * return.  It must also outrank the generic error mask, which it is a
     * member of.
     */
    uint32_t abort_latched = ntasi_sdhc_classify_liveness(
        GL9755, 0x08000006u, 0xc2100000u, 0xc2100000u, 0x2000u, 1);
    uint32_t other_error = ntasi_sdhc_classify_liveness(
        GL9755, 0x81000006u, 0xc2100000u, 0xc2100000u, 0x2000u, 1);

    check(abort_latched == (uint32_t)NTASI_SDHC_LIVENESS_TARGET_ABORT,
          "signaled target abort outranks the generic error mask");
    check(!ntasi_sdhc_liveness_permits_aperture(abort_latched),
          "a latched target abort refuses the aperture");
    check(!ntasi_sdhc_liveness_permits_config(abort_latched),
          "a latched target abort refuses further config access");

    check(other_error == (uint32_t)NTASI_SDHC_LIVENESS_ERROR_LATCHED,
          "another latched error is ERROR_LATCHED");
    check(ntasi_sdhc_liveness_permits_aperture(other_error),
          "a benign latched error still permits the aperture");
}

static void test_liveness_accepts_a_healthy_function(void)
{
    check(ntasi_sdhc_classify_liveness(GL9755, 0x00100006u, 0xc2100000u,
                                       0xc2100000u, 0x2000u, 1) ==
              (uint32_t)NTASI_SDHC_LIVENESS_OK,
          "a live GL9755 with decode on and the link up is OK");
    check(ntasi_sdhc_liveness_permits_config(
              (uint32_t)NTASI_SDHC_LIVENESS_OK) &&
              ntasi_sdhc_liveness_permits_aperture(
                  (uint32_t)NTASI_SDHC_LIVENESS_OK),
          "OK permits both");
    /* NOT_PROBED is the shipped default and must permit nothing. */
    check(!ntasi_sdhc_liveness_permits_config(
              (uint32_t)NTASI_SDHC_LIVENESS_NOT_PROBED) &&
              !ntasi_sdhc_liveness_permits_aperture(
                  (uint32_t)NTASI_SDHC_LIVENESS_NOT_PROBED),
          "NOT_PROBED -- the default -- permits nothing");
    check(!ntasi_sdhc_liveness_permits_config(
              (uint32_t)NTASI_SDHC_LIVENESS_CONFIG_UNREADABLE),
          "an unreadable config space permits nothing further");
}

static void test_aperture_bounds_are_enforced(void)
{
    check(ntasi_sdhc_aperture_permits(0xc2100000ull, 0x1000u, 0x100u),
          "a 4 KiB grant covers a 256-byte read");
    check(ntasi_sdhc_aperture_permits(0xc2100000ull, 0x100u, 0x100u),
          "an exactly-sized grant is permitted");
    check(!ntasi_sdhc_aperture_permits(0xc2100000ull, 0xffu, 0x100u),
          "a grant one byte short is refused");
    check(!ntasi_sdhc_aperture_permits(0xc2100000ull, 0u, 0x100u),
          "a zero-length grant is refused");
    check(!ntasi_sdhc_aperture_permits(0u, 0x1000u, 0x100u),
          "a zero base is refused");
    check(!ntasi_sdhc_aperture_permits(0xc2100000ull, 0x1000u, 0u),
          "a zero requirement is refused rather than trivially allowed");
}

/* A scripted config space for the capability walk. */
struct fake_config {
    uint32_t values[0x100u / 4u];
    int fail_at;
    int reads;
};

static bool fake_config_read(void *context, uint32_t offset, uint32_t *value)
{
    struct fake_config *config = (struct fake_config *)context;

    config->reads += 1;
    if (config->fail_at != 0 && config->reads >= config->fail_at)
        return false;
    if ((offset & 3u) != 0u || offset >= 0x100u)
        return false;
    *value = config->values[offset / 4u];
    return true;
}

/*
 * The width classifier, against the values MEASURED bare metal on 2026-08-06:
 * the ULONG at 0x2c read 0x00000003 with the internal clock enabled, and the
 * ULONG at 0x40 read 0x396a3281.  Those are the fixtures, so a regression here
 * is a regression against real silicon rather than an invented one.
 */
static void test_width_classifier_separates_dead_from_narrow(void)
{
    const uint32_t clk = 0x00000003u; /* 0x2c: INTCLK_EN|INTCLK_STABLE, SRST 0 */
    const uint32_t caps = 0x396a3281u; /* 0x40, measured */

    /* Sub-word agrees with the ULONG slices: sound, and the bug is elsewhere. */
    check(ntasi_sdhc_classify_width(clk, caps, 0x0003u, 0x00u, 0x3281u) ==
              (uint32_t)NTASI_SDHC_WIDTH_CONSISTENT,
          "matching sub-word reads are CONSISTENT");

    /* The headline case: ULONG is fine, every sub-word read is all-ones. */
    check(ntasi_sdhc_classify_width(clk, caps, 0xffffu, 0xffu, 0xffffu) ==
              (uint32_t)NTASI_SDHC_WIDTH_ALL_ONES,
          "all-ones sub-word over a live ULONG is ALL_ONES");

    /*
     * A dead aperture reads all-ones at EVERY width, which makes every
     * comparison trivially equal.  It must not be reported as CONSISTENT --
     * this is the ordering bug the classifier is written to avoid.
     */
    check(ntasi_sdhc_classify_width(0xffffffffu, 0xffffffffu, 0xffffu, 0xffu,
                                    0xffffu) ==
              (uint32_t)NTASI_SDHC_WIDTH_ULONG_DEAD,
          "all-ones at every width is ULONG_DEAD, not CONSISTENT");

    /* Byte lanes mangled rather than dropped. */
    check(ntasi_sdhc_classify_width(clk, caps, 0x0300u, 0x00u, 0x8132u) ==
              (uint32_t)NTASI_SDHC_WIDTH_MISMATCH,
          "byte-swapped sub-word reads are MISMATCH");

    /*
     * A register that is legitimately 0xffff at both widths must not be a
     * fault: here the ULONG at 0x2c is 0x0000ffff and the halfword agrees.
     */
    check(ntasi_sdhc_classify_width(0x0000ffffu, caps, 0xffffu, 0x00u,
                                    0x3281u) ==
              (uint32_t)NTASI_SDHC_WIDTH_CONSISTENT,
          "a legitimately all-ones register is not a width fault");

    /* Only the SOFTWARE RESET byte disagrees -- still a fault, and it is the
     * exact register whose poll produces 0xC00000A3. */
    check(ntasi_sdhc_classify_width(clk, caps, 0x0003u, 0xffu, 0x3281u) ==
              (uint32_t)NTASI_SDHC_WIDTH_MISMATCH,
          "a lone bad SOFTWARE RESET byte is still reported");
}

static void test_capability_walk_is_bounded(void)
{
    struct fake_config config;
    uint32_t offset = 0xdeadu;

    /* A well-formed list: 0x40 vendor -> 0x50 MSI -> 0x60 PCI Express. */
    memset(&config, 0, sizeof(config));
    config.values[0x04u / 4u] = 0x00100000u;      /* status: CAP_LIST set */
    config.values[0x34u / 4u] = 0x00000040u;      /* capability pointer */
    config.values[0x40u / 4u] = 0x00005009u;      /* id 0x09, next 0x50 */
    config.values[0x50u / 4u] = 0x00006005u;      /* id 0x05, next 0x60 */
    config.values[0x60u / 4u] = 0x00000010u;      /* id 0x10, next 0 */
    check(ntasi_sdhc_find_pcie_capability(fake_config_read, &config, &offset),
          "the PCI Express capability is found");
    check(offset == 0x60u, "and at the right offset");

    /* CAP_LIST clear: the pointer at 0x34 is a reserved byte, do not follow. */
    config.values[0x04u / 4u] = 0u;
    offset = 0xdeadu;
    check(!ntasi_sdhc_find_pcie_capability(fake_config_read, &config, &offset),
          "no capability list means no walk");
    check(offset == 0u, "and the output is zeroed");

    /* A self-referential list must terminate on the hop budget, not spin. */
    memset(&config, 0, sizeof(config));
    config.values[0x04u / 4u] = 0x00100000u;
    config.values[0x34u / 4u] = 0x00000040u;
    config.values[0x40u / 4u] = 0x00004009u;      /* id 0x09, next 0x40 */
    offset = 0xdeadu;
    check(!ntasi_sdhc_find_pcie_capability(fake_config_read, &config, &offset),
          "a looping capability list terminates");

    /* A pointer inside the standard header is never followed. */
    memset(&config, 0, sizeof(config));
    config.values[0x04u / 4u] = 0x00100000u;
    config.values[0x34u / 4u] = 0x00000010u;
    offset = 0xdeadu;
    check(!ntasi_sdhc_find_pcie_capability(fake_config_read, &config, &offset),
          "a capability pointer below 0x40 is refused");

    /* An all-ones header ends the walk instead of being decoded. */
    memset(&config, 0, sizeof(config));
    config.values[0x04u / 4u] = 0x00100000u;
    config.values[0x34u / 4u] = 0x00000040u;
    config.values[0x40u / 4u] = 0xffffffffu;
    offset = 0xdeadu;
    check(!ntasi_sdhc_find_pcie_capability(fake_config_read, &config, &offset),
          "an all-ones capability header ends the walk");

    /* A reader that stops answering ends the walk rather than looping. */
    memset(&config, 0, sizeof(config));
    config.values[0x04u / 4u] = 0x00100000u;
    config.values[0x34u / 4u] = 0x00000040u;
    config.values[0x40u / 4u] = 0x00005009u;
    config.fail_at = 3;
    offset = 0xdeadu;
    check(!ntasi_sdhc_find_pcie_capability(fake_config_read, &config, &offset),
          "a failing reader ends the walk");

    /* No reader at all is a refusal, not a crash. */
    check(!ntasi_sdhc_find_pcie_capability(NULL, NULL, &offset),
          "a null reader is refused");
    check(!ntasi_sdhc_find_pcie_capability(fake_config_read, &config, NULL),
          "a null output is refused");
}

int main(void)
{
    test_message_with_zero_group_is_rewritten();
    test_message_with_nonzero_group_is_untouched();
    test_line_based_is_untouched();
    test_non_interrupt_resources_are_untouched();
    test_empty_and_absent_lists_are_untouched();
    test_first_interrupt_wins();
    test_interrupt_in_a_later_full_descriptor();
    test_malformed_lists_are_refused();
    test_apply_revalidates_the_buffer();
    test_sentinel_is_non_zero();
    test_all_processor_affinity_is_pinned();
    test_pinned_mask_is_always_one_granted_processor();
    test_single_processor_affinity_is_untouched();
    test_affinity_refusals();
    test_affinity_apply_revalidates_the_buffer();
    test_both_policies_latch_the_same_descriptor();
    test_descriptor_view_decodes_both_halves();
    test_memory_aperture_is_located();
    test_liveness_refuses_a_function_that_is_not_answering();
    test_liveness_refuses_a_foreign_function();
    test_liveness_refuses_a_down_link();
    test_link_status_is_only_evidence_when_the_part_reports_it();
    test_liveness_separates_config_from_aperture();
    test_liveness_target_abort_is_fail_closed();
    test_liveness_accepts_a_healthy_function();
    test_aperture_bounds_are_enforced();
    test_capability_walk_is_bounded();
    test_width_classifier_separates_dead_from_narrow();
    printf("AppleSdhcCore: raw interrupt descriptor rewrite contract passed\n");
    printf("AppleSdhcCore: translated affinity pin contract passed\n");
    printf("AppleSdhcCore: read-only observation contract passed\n");
    printf("AppleSdhcCore: fail-closed hardware-access ladder passed\n");
    return 0;
}
