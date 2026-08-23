/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleIspBootCore.
 *
 * The handshake-step table is the important one.  Stage 2 and stage 3 use
 * DIFFERENT scratch registers with OPPOSITE polarities, and shutdown uses a
 * third register; getting any of that wrong hangs the boot for a full second
 * per stage and then reports a generic timeout.  Pinning it as data means the
 * driver and the tests cannot drift apart.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleIspBootCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/* Numbers from a real boot: the IPC surface sits just above the firmware. */
#define IPC_IOVA 0x00c48000ull
#define IPC_SIZE 0x1c000ull

static void test_handshake_table(void)
{
    const struct ntasi_isp_handshake_step *s;

    check(NTASI_ISP_HANDSHAKE_COUNT == 4);

    /* Stage 1 is poll-only: CONTROL = 0x10 is what triggers it. */
    s = &ntasi_isp_handshake_steps[NTASI_ISP_HANDSHAKE_STAGE1];
    check(!s->write_valid);
    check(s->poll_gpio == 7);
    check(s->poll_equals == NTASI_ISP_FW_MAGIC_ALIVE);
    check(s->poll_equals == 0x8042006);

    /* Stage 2: write the request into gpio[7], wait for ALIVE on gpio[7]. */
    s = &ntasi_isp_handshake_steps[NTASI_ISP_HANDSHAKE_STAGE2];
    check(s->write_valid);
    check(s->write_gpio == 7);
    check(s->write_value == NTASI_ISP_FW_MAGIC_REQUEST);
    check(s->write_value == 0xf7fbdff9);
    check(s->poll_gpio == 7);
    check(s->poll_equals == NTASI_ISP_FW_MAGIC_ALIVE);

    /*
     * Stage 3 is the trap: gpio[3], and the host writes ALIVE and waits for
     * ZERO.  If this ever reads "poll_equals == ALIVE" the poll succeeds on its
     * first read because the host just wrote that value itself, and the driver
     * proceeds to parse a channel table the firmware has not published.
     */
    s = &ntasi_isp_handshake_steps[NTASI_ISP_HANDSHAKE_STAGE3];
    check(s->write_valid);
    check(s->write_gpio == 3);
    check(s->write_value == NTASI_ISP_FW_MAGIC_ALIVE);
    check(s->poll_gpio == 3);
    check(s->poll_equals == 0);
    check(s->write_value != s->poll_equals);

    /* Shutdown uses gpio[0], not gpio[7]. */
    s = &ntasi_isp_handshake_steps[NTASI_ISP_HANDSHAKE_SHUTDOWN];
    check(s->write_valid);
    check(s->write_gpio == 0);
    check(s->write_value == NTASI_ISP_FW_MAGIC_REQUEST);
    check(s->poll_gpio == 0);
    check(s->poll_equals == NTASI_ISP_FW_MAGIC_ALIVE);

    {
        uint32_t i;

        for (i = 0; i < (uint32_t)NTASI_ISP_HANDSHAKE_COUNT; i++) {
            s = &ntasi_isp_handshake_steps[i];
            check(s->name != NULL && s->name[0] != '\0');
            check(s->poll_gpio < NTASI_ISP_GPIO_COUNT);
            check(!s->write_valid || s->write_gpio < NTASI_ISP_GPIO_COUNT);
            check(s->poll_tries == 1000);
        }
    }
}

static void test_wfi_mask_is_three_not_four(void)
{
    /*
     * isp-fw.c:24 `#define ISP_COPROC_IN_WFI 0x3`, tested with `status & mask`.
     * An earlier revision of AppleIspCore.h carried 0x4, which would have made
     * the reset poll wait 1000 ms for a bit the firmware never sets and then
     * fail the whole bring-up with -ENODEV.
     */
    check(NTASI_ISP_COPROC_IN_WFI == 0x3);
    check(ntasi_isp_coproc_in_wfi(0x1));
    check(ntasi_isp_coproc_in_wfi(0x2));
    check(ntasi_isp_coproc_in_wfi(0x3));
    check(ntasi_isp_coproc_in_wfi(0xffffffffu));
    check(!ntasi_isp_coproc_in_wfi(0x0));
    check(!ntasi_isp_coproc_in_wfi(0x4));
    check(!ntasi_isp_coproc_in_wfi(0xfffffffcu));
}

static void test_reset_constants(void)
{
    uint32_t i;

    check(NTASI_ISP_RESET_EDPRCR_VALUE == 0x2);
    check(NTASI_ISP_RESET_FABRIC_VALUE == 0xff00ff);
    check(NTASI_ISP_RESET_IRQ_MASK_VALUE == 0xffffffffu);
    check(NTASI_ISP_RESET_FABRIC_COUNT == 4);
    check(NTASI_ISP_RESET_POLL_TRIES == 128);
    check(NTASI_ISP_MBOX_IRQ_ENABLE_ALL == 0xf);

    check(ntasi_isp_reset_fabric_offsets[0] == 0x738);
    check(ntasi_isp_reset_fabric_offsets[1] == 0x798);
    check(ntasi_isp_reset_fabric_offsets[2] == 0x7f8);
    check(ntasi_isp_reset_fabric_offsets[3] == 0x858);
    /* The stride is 0x60 across all four. */
    for (i = 1; i < NTASI_ISP_RESET_FABRIC_COUNT; i++)
        check(ntasi_isp_reset_fabric_offsets[i] -
                  ntasi_isp_reset_fabric_offsets[i - 1] == 0x60);
    /* And they must all be inside the coproc window. */
    for (i = 0; i < NTASI_ISP_RESET_FABRIC_COUNT; i++)
        check(ntasi_isp_reset_fabric_offsets[i] < NTASI_ISP_COPROC_SIZE);

    /* The two unnamed poll registers sit just past the fabric block. */
    check(NTASI_ISP_COPROC_POLL_A == 0x818);
    check(NTASI_ISP_COPROC_POLL_B == 0x81c);
}

static void test_stage2_layout_arithmetic(void)
{
    struct ntasi_isp_stage2_layout layout;

    /* A plausible firmware-reported offset. */
    check(ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, 0x1000, 0x118, &layout));
    check(layout.args_iova == IPC_IOVA + 0x1000 + 0x40);
    check(layout.args_offset_in_surface == 0x1040);
    check(layout.cmd_iova == layout.args_iova + 0x180 + 0x40);
    check(layout.cmd_offset_in_surface == 0x1040 + 0x180 + 0x40);
    check(layout.cmd_space == IPC_SIZE - layout.cmd_offset_in_surface);
    check(layout.cmd_space >= 0x118);

    /* Offset zero is legal; the two 0x40 gaps still apply. */
    check(ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, 0, 0x118, &layout));
    check(layout.args_iova == IPC_IOVA + 0x40);
    check(layout.cmd_iova == IPC_IOVA + 0x40 + 0x180 + 0x40);

    /*
     * args_offset is firmware-supplied, so every hostile value must be
     * rejected rather than wrapped into a small in-surface address.
     */
    check(!ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, 0xffffffffu, 0x118, &layout));
    check(!ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, (uint32_t)IPC_SIZE, 0x118,
                                   &layout));
    /* Just enough room for the bootargs but not for a command block. */
    check(!ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE,
                                   (uint32_t)(IPC_SIZE - 0x40 - 0x180), 0x118,
                                   &layout));
    /* Degenerate inputs. */
    check(!ntasi_isp_stage2_layout(IPC_IOVA, 0, 0, 0x118, &layout));
    check(!ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, 0, 0, &layout));
    check(!ntasi_isp_stage2_layout(UINT64_MAX - 0x10, 0x1000, 0, 0x118, &layout));
    check(!ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, 0, 0x118, NULL));

    /* The gaps are 0x40 each, and the block between them is 0x180. */
    check(NTASI_ISP_BOOTARGS_GAP == 0x40);
    check(NTASI_ISP_BOOTARGS_SIZE == 0x180);
}

static void test_stage2_reported_values(void)
{
    bool expected = false;

    check(ntasi_isp_stage2_channel_count_is_sane(7, &expected));
    check(expected);
    check(ntasi_isp_stage2_channel_count_is_sane(6, &expected));
    check(!expected);
    check(!ntasi_isp_stage2_channel_count_is_sane(0, &expected));
    check(!ntasi_isp_stage2_channel_count_is_sane(17, &expected));
    check(!ntasi_isp_stage2_channel_count_is_sane(0xffffffffu, &expected));
    check(ntasi_isp_stage2_channel_count_is_sane(7, NULL));

    check(ntasi_isp_stage2_extra_size_is_sane(0x40000));
    check(!ntasi_isp_stage2_extra_size_is_sane(0));
    check(!ntasi_isp_stage2_extra_size_is_sane(NTASI_ISP_EXTRA_HEAP_MAX + 1u));
    check(!ntasi_isp_stage2_extra_size_is_sane(0xffffffffu));

    /* The register indices gpio[0..3] carry at stage 2 and stage 3. */
    check(NTASI_ISP_GPIO_STAGE2_CHANNEL_COUNT == 0);
    check(NTASI_ISP_GPIO_STAGE2_ARGS_OFFSET == 1);
    check(NTASI_ISP_GPIO_STAGE2_EXTRA_SIZE == 3);
    check(NTASI_ISP_GPIO_STAGE2_ARGS_IOVA_LO == 0);
    check(NTASI_ISP_GPIO_STAGE2_ARGS_IOVA_HI == 1);
    check(NTASI_ISP_GPIO_STAGE3_TABLE_IOVA_LO == 0);
    check(NTASI_ISP_GPIO_STAGE3_TABLE_IOVA_HI == 1);
}

static void test_bootargs_offsets_are_the_packed_layout(void)
{
    /*
     * Recomputed from the __packed struct, NOT from its field names.  The
     * reference calls the u32 at 0x34 `pad_40`, the one at 0x54 `pad_60`, the
     * one at 0x6c `pad_7c`, the one at 0xa0 `pad_b0` and the one at 0xa8
     * `pad_b8`.  Only `pad_c0` matches its own name.
     */
    check(NTASI_ISP_BOOTARGS_IPC_IOVA_OFFSET == 0x08);
    check(NTASI_ISP_BOOTARGS_SHARED_BASE_OFFSET == 0x10);
    check(NTASI_ISP_BOOTARGS_SHARED_SIZE_OFFSET == 0x18);
    check(NTASI_ISP_BOOTARGS_EXTRA_IOVA_OFFSET == 0x20);
    check(NTASI_ISP_BOOTARGS_EXTRA_SIZE_OFFSET == 0x28);
    check(NTASI_ISP_BOOTARGS_PLATFORM_ID_OFFSET == 0x30);
    check(NTASI_ISP_BOOTARGS_LOGBUF_ADDR_OFFSET == 0x38);
    check(NTASI_ISP_BOOTARGS_IPC_SIZE_OFFSET == 0x50);
    check(NTASI_ISP_BOOTARGS_UNK5_OFFSET == 0x68);
    check(NTASI_ISP_BOOTARGS_UNK7_OFFSET == 0xa4);
    check(NTASI_ISP_BOOTARGS_UNK_IOVA1_OFFSET == 0xbc);
    check(NTASI_ISP_BOOTARGS_UNK9_OFFSET == 0x17c);
    /* unk9 is the last u32 in the block. */
    check(NTASI_ISP_BOOTARGS_UNK9_OFFSET + 4 == NTASI_ISP_BOOTARGS_SIZE);
    /* pad_c0[47] runs from 0xc0 to 0x17b, which is 47 u32s. */
    check((NTASI_ISP_BOOTARGS_UNK9_OFFSET - 0xc0) / 4 == 47);
}

static void test_bootargs_build(void)
{
    uint8_t block[NTASI_ISP_BOOTARGS_SIZE];
    struct ntasi_isp_bootargs_input in;
    struct ntasi_isp_stage2_layout layout;
    uint64_t heap_top = NTASI_ISP_FW_IOVA_SPAN; /* 0xc48000 */
    size_t i;

    check(ntasi_isp_stage2_layout(IPC_IOVA, IPC_SIZE, 0x1000, 0x118, &layout));

    memset(&in, 0, sizeof(in));
    in.ipc_iova = IPC_IOVA;
    in.ipc_size = IPC_SIZE;
    in.heap_top = heap_top;
    in.extra_iova = 0x00d00000ull;
    in.extra_size = 0x40000;
    in.args_iova = layout.args_iova;
    in.platform_id = NTASI_ISP_J414S_PLATFORM_ID;

    memset(block, 0xa5, sizeof(block));
    check(ntasi_isp_bootargs_build(block, sizeof(block), &in) ==
          NTASI_ISP_BOOTARGS_SIZE);

    check(ntasi_isp_bootargs_get64(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_IPC_IOVA_OFFSET) == IPC_IOVA);
    check(ntasi_isp_bootargs_get32(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_IPC_SIZE_OFFSET) == IPC_SIZE);
    /* shared_base = heap_top & 0xffffffff; shared_size = 0x10000000 - base. */
    check(ntasi_isp_bootargs_get64(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_SHARED_BASE_OFFSET) ==
          heap_top);
    check(ntasi_isp_bootargs_get64(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_SHARED_SIZE_OFFSET) ==
          NTASI_ISP_SHARED_WINDOW_CEILING - heap_top);
    check(ntasi_isp_bootargs_get64(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_EXTRA_IOVA_OFFSET) ==
          0x00d00000ull);
    check(ntasi_isp_bootargs_get64(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_EXTRA_SIZE_OFFSET) == 0x40000);
    check(ntasi_isp_bootargs_get32(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_PLATFORM_ID_OFFSET) == 7);
    check(ntasi_isp_bootargs_get32(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_UNK5_OFFSET) == 0x40);
    check(ntasi_isp_bootargs_get32(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_UNK7_OFFSET) == 0x1);
    check(ntasi_isp_bootargs_get32(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_UNK9_OFFSET) == 0x3);
    /* unk_iova1 points twelve bytes before the end of this very block. */
    check(ntasi_isp_bootargs_get32(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_UNK_IOVA1_OFFSET) ==
          (uint32_t)((layout.args_iova + NTASI_ISP_BOOTARGS_SIZE - 0xc) & 0xffffffffu));
    /* logbuf stays zero: the reference never fills it in. */
    check(ntasi_isp_bootargs_get64(block, sizeof(block),
                                   NTASI_ISP_BOOTARGS_LOGBUF_ADDR_OFFSET) == 0);

    /* Every declared pad must actually be zero. */
    check(block[0x00] == 0 && block[0x07] == 0);
    for (i = 0xc0; i < 0x17c; i++)
        check(block[i] == 0);

    /* The J314 platform id must be refused, not encoded. */
    in.platform_id = 3;
    memset(block, 0xa5, sizeof(block));
    check(ntasi_isp_bootargs_build(block, sizeof(block), &in) == 0u);
    check(block[0] == 0xa5);
    in.platform_id = NTASI_ISP_J414S_PLATFORM_ID;

    /* A heap_top at or above the shared ceiling would give a negative size. */
    in.heap_top = NTASI_ISP_SHARED_WINDOW_CEILING;
    check(ntasi_isp_bootargs_build(block, sizeof(block), &in) == 0u);
    in.heap_top = heap_top;

    /* Short buffer, zero sizes. */
    check(ntasi_isp_bootargs_build(block, NTASI_ISP_BOOTARGS_SIZE - 1, &in) == 0u);
    in.extra_size = 0;
    check(ntasi_isp_bootargs_build(block, sizeof(block), &in) == 0u);
    in.extra_size = 0x40000;
    in.ipc_size = 0;
    check(ntasi_isp_bootargs_build(block, sizeof(block), &in) == 0u);
    check(ntasi_isp_bootargs_build(NULL, sizeof(block), &in) == 0u);
    check(ntasi_isp_bootargs_build(block, sizeof(block), NULL) == 0u);

    /* Accessors must refuse to read past the block. */
    check(ntasi_isp_bootargs_get64(block, sizeof(block), 0x17c) == 0u);
    check(ntasi_isp_bootargs_get32(block, sizeof(block), 0x17d) == 0u);
}

static void test_marker_and_magic_values(void)
{
    check(NTASI_ISP_FW_MAGIC_ALIVE == 0x8042006);
    check(NTASI_ISP_FW_MAGIC_ALIVE == NTASI_ISP_FW_MAGIC_STAGE1);
    check(NTASI_ISP_FW_MAGIC_REQUEST == 0xf7fbdff9);
    check(NTASI_ISP_FW_MARKER_IRQ_TEARDOWN == 0xfeedbabe);
    /* The two magics must not collide, or a stage would self-satisfy. */
    check(NTASI_ISP_FW_MAGIC_ALIVE != NTASI_ISP_FW_MAGIC_REQUEST);
}

int main(void)
{
    test_handshake_table();
    test_wfi_mask_is_three_not_four();
    test_reset_constants();
    test_stage2_layout_arithmetic();
    test_stage2_reported_values();
    test_bootargs_offsets_are_the_packed_layout();
    test_bootargs_build();
    test_marker_and_magic_values();

    if (failures != 0) {
        printf("apple-isp-boot: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-isp-boot: three-stage handshake and bootargs passed\n");
    return 0;
}
