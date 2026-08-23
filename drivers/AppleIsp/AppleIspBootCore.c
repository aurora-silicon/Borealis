/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * The Apple ISP firmware handshake.  See AppleIspBootCore.h for the protocol.
 */

#include "AppleIspBootCore.h"

static void isp_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void isp_put64(uint8_t *p, uint64_t v)
{
    isp_put32(p, (uint32_t)(v & 0xffffffffu));
    isp_put32(p + 4, (uint32_t)((v >> 32) & 0xffffffffu));
}

static uint32_t isp_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t isp_get64(const uint8_t *p)
{
    return (uint64_t)isp_get32(p) | ((uint64_t)isp_get32(p + 4) << 32);
}

const struct ntasi_isp_handshake_step
    ntasi_isp_handshake_steps[NTASI_ISP_HANDSHAKE_COUNT] = {
        /*
         * Stage 1 does not write a scratch word at all: CONTROL = 0x10 is the
         * trigger, and gpio[7] simply transitions 0 -> 0x8042006.
         */
        { "stage1-alive", 0u, 0u, 7u, NTASI_ISP_FW_MAGIC_ALIVE,
          NTASI_ISP_STAGE_POLL_TRIES, false },
        /* Stage 2: write the request into gpio[7], wait for it to become ALIVE. */
        { "stage2-bootargs", 7u, NTASI_ISP_FW_MAGIC_REQUEST, 7u,
          NTASI_ISP_FW_MAGIC_ALIVE, NTASI_ISP_STAGE_POLL_TRIES, true },
        /*
         * Stage 3 inverts the polarity: the host writes ALIVE into gpio[3] and
         * waits for the firmware to clear it to zero.  Copying stage 2's
         * "poll for ALIVE" here would appear to succeed instantly, because the
         * host just wrote that value itself.
         */
        { "stage3-channels", 3u, NTASI_ISP_FW_MAGIC_ALIVE, 3u, 0u,
          NTASI_ISP_STAGE_POLL_TRIES, true },
        /* Shutdown uses gpio[0], not gpio[7]. */
        { "shutdown", 0u, NTASI_ISP_FW_MAGIC_REQUEST, 0u,
          NTASI_ISP_FW_MAGIC_ALIVE, NTASI_ISP_STAGE_POLL_TRIES, true },
};

const uint32_t ntasi_isp_reset_fabric_offsets[NTASI_ISP_RESET_FABRIC_COUNT] = {
    NTASI_ISP_COPROC_FABRIC_0,
    NTASI_ISP_COPROC_FABRIC_1,
    NTASI_ISP_COPROC_FABRIC_2,
    NTASI_ISP_COPROC_FABRIC_3,
};

bool ntasi_isp_coproc_in_wfi(uint32_t status)
{
    /* isp-fw.c:249 -- a mask test, not an equality test. */
    return (status & NTASI_ISP_COPROC_IN_WFI) != 0u;
}

bool ntasi_isp_stage2_channel_count_is_sane(uint32_t count, bool *expected)
{
    if (expected != NULL)
        *expected = (count == 7u);

    /*
     * isp-fw.c:377-384 treats zero as fatal and anything other than 7 as a
     * warning.  We keep the warning non-fatal (a future SoC may legitimately
     * differ) but impose the ceiling AppleIspIpcCore enforces, because a count
     * out of shared memory is otherwise an unbounded allocation request.
     */
    return count != 0u && count <= 16u;
}

bool ntasi_isp_stage2_extra_size_is_sane(uint32_t extra_size)
{
    /*
     * Not in the reference, which hands gpio[3] straight to the allocator.  The
     * observed value is a few hundred kilobytes; a firmware that asks for 4 GB
     * should be refused here rather than in the page allocator.
     */
    return extra_size != 0u && extra_size <= NTASI_ISP_EXTRA_HEAP_MAX;
}

bool ntasi_isp_stage2_layout(uint64_t ipc_iova, uint64_t ipc_size,
                             uint32_t args_offset, uint32_t max_command_size,
                             struct ntasi_isp_stage2_layout *out)
{
    uint64_t args_offset_in_surface;
    uint64_t cmd_offset_in_surface;
    uint64_t ipc_end;

    if (out == NULL)
        return false;
    if (ipc_size == 0u || max_command_size == 0u)
        return false;

    ipc_end = ipc_iova + ipc_size;
    if (ipc_end < ipc_iova)
        return false;

    /*
     * args_offset comes out of a firmware-written scratch register.  Everything
     * derived from it is computed in 64 bits and range-checked against the
     * surface before any of it is handed back.
     */
    args_offset_in_surface = (uint64_t)args_offset + NTASI_ISP_BOOTARGS_GAP;
    if (args_offset_in_surface >= ipc_size)
        return false;
    if (ipc_size - args_offset_in_surface < NTASI_ISP_BOOTARGS_SIZE)
        return false;

    cmd_offset_in_surface =
        args_offset_in_surface + NTASI_ISP_BOOTARGS_SIZE + NTASI_ISP_BOOTARGS_GAP;
    if (cmd_offset_in_surface >= ipc_size)
        return false;
    if (ipc_size - cmd_offset_in_surface < max_command_size)
        return false;

    out->args_offset_in_surface = args_offset_in_surface;
    out->args_iova = ipc_iova + args_offset_in_surface;
    out->cmd_offset_in_surface = cmd_offset_in_surface;
    out->cmd_iova = ipc_iova + cmd_offset_in_surface;
    out->cmd_space = ipc_size - cmd_offset_in_surface;
    return true;
}

size_t ntasi_isp_bootargs_build(uint8_t *buf, size_t len,
                                const struct ntasi_isp_bootargs_input *in)
{
    size_t i;
    uint64_t shared_base;
    uint64_t shared_size;
    uint64_t unk_iova1;

    if (buf == NULL || in == NULL || len < NTASI_ISP_BOOTARGS_SIZE)
        return 0u;

    /*
     * The J414s platform id.  Sending 3 -- the value the include chain would
     * give you if you stopped reading at t600x-j314-j316.dtsi -- selects a
     * different sensor configuration set inside the firmware.  Refuse rather
     * than encode it.
     */
    if (in->platform_id != NTASI_ISP_J414S_PLATFORM_ID)
        return 0u;

    shared_base = in->heap_top & 0xffffffffu;
    if (shared_base >= NTASI_ISP_SHARED_WINDOW_CEILING)
        return 0u;
    shared_size = NTASI_ISP_SHARED_WINDOW_CEILING - shared_base;

    if (in->ipc_size == 0u || in->extra_size == 0u)
        return 0u;

    for (i = 0; i < NTASI_ISP_BOOTARGS_SIZE; i++)
        buf[i] = 0u;

    isp_put64(buf + NTASI_ISP_BOOTARGS_IPC_IOVA_OFFSET, in->ipc_iova);
    isp_put64(buf + NTASI_ISP_BOOTARGS_SHARED_BASE_OFFSET, shared_base);
    isp_put64(buf + NTASI_ISP_BOOTARGS_SHARED_SIZE_OFFSET, shared_size);
    isp_put64(buf + NTASI_ISP_BOOTARGS_EXTRA_IOVA_OFFSET, in->extra_iova);
    isp_put64(buf + NTASI_ISP_BOOTARGS_EXTRA_SIZE_OFFSET, in->extra_size);
    isp_put32(buf + NTASI_ISP_BOOTARGS_PLATFORM_ID_OFFSET, in->platform_id);
    /*
     * logbuf_addr/size/entsize stay zero.  The reference declares them and
     * never fills them in; the firmware log arrives over the TERMINAL channel
     * and through a SHAREDMALLOC "LOG" surface instead.
     */
    isp_put32(buf + NTASI_ISP_BOOTARGS_IPC_SIZE_OFFSET,
              (uint32_t)(in->ipc_size & 0xffffffffu));
    isp_put32(buf + NTASI_ISP_BOOTARGS_UNK5_OFFSET, NTASI_ISP_BOOTARGS_UNK5);
    isp_put32(buf + NTASI_ISP_BOOTARGS_UNK7_OFFSET, NTASI_ISP_BOOTARGS_UNK7);

    /*
     * unk_iova1 is a 32-bit field holding a pointer back into this very block:
     * args_iova + 0x180 - 0xc, i.e. twelve bytes before its end.  The reference
     * assigns a 64-bit value to a u32 and lets the compiler truncate; we do the
     * truncation explicitly so it is visible that only the low 32 bits travel.
     */
    unk_iova1 = in->args_iova + NTASI_ISP_BOOTARGS_SIZE -
                NTASI_ISP_BOOTARGS_UNK_IOVA1_BACKOFF;
    isp_put32(buf + NTASI_ISP_BOOTARGS_UNK_IOVA1_OFFSET,
              (uint32_t)(unk_iova1 & 0xffffffffu));

    isp_put32(buf + NTASI_ISP_BOOTARGS_UNK9_OFFSET, NTASI_ISP_BOOTARGS_UNK9);

    return NTASI_ISP_BOOTARGS_SIZE;
}

uint64_t ntasi_isp_bootargs_get64(const uint8_t *buf, size_t len, uint32_t offset)
{
    if (buf == NULL || (size_t)offset + 8u > len)
        return 0u;
    return isp_get64(buf + offset);
}

uint32_t ntasi_isp_bootargs_get32(const uint8_t *buf, size_t len, uint32_t offset)
{
    if (buf == NULL || (size_t)offset + 4u > len)
        return 0u;
    return isp_get32(buf + offset);
}
