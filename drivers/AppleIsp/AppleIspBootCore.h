/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_BOOT_CORE_H
#define NTASI_APPLE_ISP_BOOT_CORE_H

/*
 * The three-stage Apple ISP firmware handshake: its magic numbers, its
 * scratch-register protocol, its 0x180-byte bootargs block, and the address
 * arithmetic that places that block inside the shared IPC surface.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * at Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd (isp-fw.c).
 * Magic values, register indices and structure offsets are firmware facts; the
 * code is this project's own.  See LICENSES.md.
 *
 * ==========================================================================
 * THIS IS NOT RTKIT
 * ==========================================================================
 * Every other Apple coprocessor in this tree speaks the generic Apple RTKit
 * mailbox protocol, and this repo has an AppleRtkit/AppleAscCore for it.  The
 * ISP does not use it and neither does Asahi's driver -- there is no
 * drivers/soc/apple/rtkit.c dependency anywhere in isp-fw.c.  Instead the host
 * and firmware trade fixed magic constants through eight 32-bit scratch words
 * that the DT calls "gpio" but which are not pinctrl GPIOs at all.
 *
 * The whole protocol, in order:
 *
 *   stage 1   power domains up (DT order), gpio[CLOCK_EN] = 1, reset the
 *             coprocessor, zero gpio[0..7], mbox IRQs off, CONTROL = 0 then
 *             CONTROL = 0x10 (run), then poll gpio[7] until it reads
 *             0x8042006.  That token is the single most valuable measurement
 *             on this whole device: it proves the firmware image iBoot left in
 *             DRAM is intact AND that its DART mappings survived the Windows
 *             boot chain.
 *
 *   stage 2   read gpio[0] = channel count, gpio[1] = bootargs offset,
 *             gpio[3] = size of an extra heap the host must allocate.
 *             Allocate it, fill the 0x180-byte bootargs block at
 *             ipc_iova + gpio[1] + 0x40, publish its IOVA through gpio[0] and
 *             gpio[1], then write 0xf7fbdff9 into gpio[7] and poll it back to
 *             0x8042006.
 *
 *   stage 3   read the channel-table IOVA from gpio[0]/gpio[1], parse it (see
 *             AppleIspIpcCore.h), pre-ACK every COMMAND ring slot, write
 *             0x8042006 into gpio[3] and poll it back to 0.
 *
 *   shutdown  write 0xf7fbdff9 into gpio[0], send CISP_CMD_SUSPEND, poll
 *             gpio[0] back to 0x8042006.
 *
 * Note the deliberate asymmetry: stage 2 and shutdown use gpio[7] and gpio[0]
 * respectively as the doorbell, and stage 3 uses gpio[3] with the *reverse*
 * polarity (write the magic, wait for zero).  Getting a register index or a
 * polarity wrong hangs the boot with no diagnostic, so all of it is expressed
 * as data below and pinned by tests.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleIspCore.h"

/* -- magic numbers (isp-fw.c) ------------------------------------------- */

/* The firmware's "I am alive" token.  Used by stages 1, 2 and shutdown. */
#define NTASI_ISP_FW_MAGIC_ALIVE 0x8042006u
/* What the host writes to ask for the next stage.  isp-fw.c:420, :622. */
#define NTASI_ISP_FW_MAGIC_REQUEST 0xf7fbdff9u
/*
 * Written into gpio[1] when interrupts are torn down (isp-fw.c:194, with the
 * comment "real funny").  Stage 1 has a disabled code path that treats it as a
 * "the coprocessor was left running" marker; the reference disables that
 * because "this doesn't work well with system sleep".  Reproduced, including
 * the decision not to act on it.
 */
#define NTASI_ISP_FW_MARKER_IRQ_TEARDOWN 0xfeedbabeu

/* Poll budgets. */
#define NTASI_ISP_RESET_POLL_TRIES 128u   /* the 0x818 / 0x81c spin, no delay */
#define NTASI_ISP_STAGE_POLL_TRIES NTASI_ISP_FIRMWARE_MAX_TRIES /* 1000 x 1 ms */

/* mbox[IRQ_ENABLE] value that arms the four mailbox sources (isp-fw.c:210). */
#define NTASI_ISP_MBOX_IRQ_ENABLE_ALL 0xfu

/*
 * One step of the scratch-word handshake, as data.
 *
 * `write_valid` distinguishes "write this, then poll" from "just poll".
 * `poll_equals` is the value the register must reach.
 */
struct ntasi_isp_handshake_step {
    const char *name;
    uint32_t    write_gpio;  /* gpio index to write, if write_valid */
    uint32_t    write_value;
    uint32_t    poll_gpio;   /* gpio index to poll */
    uint32_t    poll_equals;
    uint32_t    poll_tries;
    bool        write_valid;
};

enum ntasi_isp_handshake {
    NTASI_ISP_HANDSHAKE_STAGE1 = 0,
    NTASI_ISP_HANDSHAKE_STAGE2,
    NTASI_ISP_HANDSHAKE_STAGE3,
    NTASI_ISP_HANDSHAKE_SHUTDOWN,
    NTASI_ISP_HANDSHAKE_COUNT
};

extern const struct ntasi_isp_handshake_step
    ntasi_isp_handshake_steps[NTASI_ISP_HANDSHAKE_COUNT];

/* -- stage 2: what the firmware tells us, and where things go ----------- */

/*
 * Registers the host READS at the start of stage 2 (isp-fw.c:372-374).
 * Recorded as named constants because gpio[0] means three different things at
 * three different moments and mixing them up is silent.
 */
#define NTASI_ISP_GPIO_STAGE2_CHANNEL_COUNT 0u
#define NTASI_ISP_GPIO_STAGE2_ARGS_OFFSET   1u
#define NTASI_ISP_GPIO_STAGE2_EXTRA_SIZE    3u
/* Registers the host WRITES at the end of stage 2: the bootargs IOVA, split. */
#define NTASI_ISP_GPIO_STAGE2_ARGS_IOVA_LO  0u
#define NTASI_ISP_GPIO_STAGE2_ARGS_IOVA_HI  1u
/* And what it READS at the start of stage 3: the channel-table IOVA, split. */
#define NTASI_ISP_GPIO_STAGE3_TABLE_IOVA_LO 0u
#define NTASI_ISP_GPIO_STAGE3_TABLE_IOVA_HI 1u

/*
 * The two 0x40-byte gaps.  isp-fw.c:392-395:
 *     args_iova = ipc_iova + args_offset + 0x40
 *     cmd_iova  = args_iova + sizeof(bootargs) + 0x40
 * Their purpose is undocumented; they are reproduced exactly.
 */
#define NTASI_ISP_BOOTARGS_GAP 0x40u

struct ntasi_isp_stage2_layout {
    uint64_t args_iova;
    uint64_t args_offset_in_surface;
    uint64_t cmd_iova;
    uint64_t cmd_offset_in_surface;
    /* Bytes left in the IPC surface after the command block starts. */
    uint64_t cmd_space;
};

/*
 * Derive the bootargs and command-block placement, validating that both land
 * inside the IPC surface with room for the largest command block.  The
 * firmware supplies args_offset, so this is untrusted arithmetic: a large
 * offset must not be allowed to wrap or to place cmd_iova past the surface.
 */
bool ntasi_isp_stage2_layout(uint64_t ipc_iova, uint64_t ipc_size,
                             uint32_t args_offset, uint32_t max_command_size,
                             struct ntasi_isp_stage2_layout *out);

/*
 * Validate the channel count the firmware reported.  Separated from
 * ntasi_isp_channel_table_parse() so the driver can report the count it
 * disliked before it has a table to parse at all.  `expected` is set true when
 * the count is the 7 every known machine reports.
 */
bool ntasi_isp_stage2_channel_count_is_sane(uint32_t count, bool *expected);

/* Same for the extra-heap size gpio[3] asks for. */
#define NTASI_ISP_EXTRA_HEAP_MAX (32u * 1024u * 1024u)
bool ntasi_isp_stage2_extra_size_is_sane(uint32_t extra_size);

/* -- the 0x180-byte bootargs block (isp-fw.c:115-138) ------------------- *
 *
 * VERIFIED offsets, computed from the packed layout rather than taken from the
 * reference's field names, several of which are wrong (`pad_40` sits at 0x34,
 * `pad_60` at 0x54, `pad_7c` at 0x6c, `pad_b0` at 0xa0, `pad_b8` at 0xa8,
 * `pad_c0` at 0xc0 -- only the last of those matches its name).
 */
#define NTASI_ISP_BOOTARGS_IPC_IOVA_OFFSET       0x08u
#define NTASI_ISP_BOOTARGS_SHARED_BASE_OFFSET    0x10u
#define NTASI_ISP_BOOTARGS_SHARED_SIZE_OFFSET    0x18u
#define NTASI_ISP_BOOTARGS_EXTRA_IOVA_OFFSET     0x20u
#define NTASI_ISP_BOOTARGS_EXTRA_SIZE_OFFSET     0x28u
#define NTASI_ISP_BOOTARGS_PLATFORM_ID_OFFSET    0x30u
#define NTASI_ISP_BOOTARGS_LOGBUF_ADDR_OFFSET    0x38u
#define NTASI_ISP_BOOTARGS_LOGBUF_SIZE_OFFSET    0x40u
#define NTASI_ISP_BOOTARGS_LOGBUF_ENTSIZE_OFFSET 0x48u
#define NTASI_ISP_BOOTARGS_IPC_SIZE_OFFSET       0x50u
#define NTASI_ISP_BOOTARGS_UNK5_OFFSET           0x68u
#define NTASI_ISP_BOOTARGS_UNK7_OFFSET           0xa4u
#define NTASI_ISP_BOOTARGS_UNK_IOVA1_OFFSET      0xbcu
#define NTASI_ISP_BOOTARGS_UNK9_OFFSET           0x17cu

/* Opaque constants, isp-fw.c:405-408.  ASSUMED meaning, VERIFIED values. */
#define NTASI_ISP_BOOTARGS_UNK5 0x40u
#define NTASI_ISP_BOOTARGS_UNK7 0x1u
#define NTASI_ISP_BOOTARGS_UNK9 0x3u
/* unk_iova1 = args_iova + sizeof(bootargs) - 0xc, truncated to 32 bits. */
#define NTASI_ISP_BOOTARGS_UNK_IOVA1_BACKOFF 0xcu

/*
 * The firmware's "shared" IOVA window is expressed relative to a fixed
 * 0x10000000 ceiling: shared_base = heap_top & 0xffffffff and
 * shared_size = 0x10000000 - shared_base (isp-fw.c:400-401).  A heap_top at or
 * above the ceiling would produce a negative size, so it is rejected.
 */
#define NTASI_ISP_SHARED_WINDOW_CEILING 0x10000000ull

struct ntasi_isp_bootargs_input {
    uint64_t ipc_iova;
    uint64_t ipc_size;
    uint64_t heap_top;   /* end of the firmware's own IOVA image */
    uint64_t extra_iova;
    uint64_t extra_size;
    uint64_t args_iova;  /* where this block itself will live */
    uint32_t platform_id;
};

/*
 * Build the block.  Returns NTASI_ISP_BOOTARGS_SIZE, or 0 with nothing written
 * if the buffer is short or an input is out of range.  platform_id must be the
 * J414s value: sending 3 (the value J414s would inherit from J314) selects a
 * different sensor configuration table inside the firmware.
 */
size_t ntasi_isp_bootargs_build(uint8_t *buf, size_t len,
                                const struct ntasi_isp_bootargs_input *in);

/* Read back a field, for tests and for a driver that wants to log what it sent. */
uint64_t ntasi_isp_bootargs_get64(const uint8_t *buf, size_t len, uint32_t offset);
uint32_t ntasi_isp_bootargs_get32(const uint8_t *buf, size_t len, uint32_t offset);

/* -- the reset sequence, as data ---------------------------------------- *
 *
 * isp_reset_coproc(), isp-fw.c:215-262.  The FABRIC and IRQ_MASK writes are
 * expressed as (offset, value) so the driver's loop and the tests agree on the
 * exact set, and so nothing can quietly drop one.
 */
#define NTASI_ISP_RESET_EDPRCR_VALUE 0x2u
#define NTASI_ISP_RESET_FABRIC_VALUE 0xff00ffu
#define NTASI_ISP_RESET_IRQ_MASK_VALUE 0xffffffffu
#define NTASI_ISP_RESET_FABRIC_COUNT 4u

extern const uint32_t ntasi_isp_reset_fabric_offsets[NTASI_ISP_RESET_FABRIC_COUNT];

/* True when a COPROC_STATUS read means "the core parked in WFI". */
bool ntasi_isp_coproc_in_wfi(uint32_t status);

#endif /* NTASI_APPLE_ISP_BOOT_CORE_H */
