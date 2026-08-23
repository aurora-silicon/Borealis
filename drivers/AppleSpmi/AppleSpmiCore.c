/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleSpmiCore.h"

#include <stddef.h>

/* regs_gen1, spmi.c:43-62. */
const struct ntasi_spmi_regs ntasi_spmi_regs_gen1 = {
    .status_offset = 0x00,
    .cmd_offset = 0x04,
    .reply_offset = 0x08,

    .status_rx_empty_mask = 0x01000000u, /* BIT(24), spmi.c:58 */
    .status_rx_count_mask = 0x00FF0000u, /* GENMASK(23,16), spmi.c:59 */
    .status_tx_empty_mask = 0x00000100u, /* BIT(8), spmi.c:60 */
    .status_tx_count_mask = 0x000000FFu, /* GENMASK(7,0), spmi.c:61 */
};

/* regs_gen4, spmi.c:64-83. */
const struct ntasi_spmi_regs ntasi_spmi_regs_gen4 = {
    .status_offset = 0x200,
    .cmd_offset = 0x210,
    .reply_offset = 0x220,

    .status_rx_empty_mask = 0x40000000u, /* BIT(30), spmi.c:79 */
    .status_rx_count_mask = 0x00FF0000u, /* GENMASK(23,16), spmi.c:80 */
    .status_tx_empty_mask = 0x00004000u, /* BIT(14), spmi.c:81 */
    .status_tx_count_mask = 0x000000FFu, /* GENMASK(7,0), spmi.c:82 */
};

int ntasi_spmi_cmd_encode(uint8_t sid, uint8_t opcode, uint16_t extra, uint32_t *cmd_out)
{
    if (cmd_out == NULL)
        return NTASI_SPMI_ERR_ARGUMENT;

    /* raw_command(), spmi.c:145-148: reject a SID outside 0..15 rather than
     * truncating it into the (wider, 7-bit) CMD_ADDR_MASK field. */
    if ((sid & ~(uint8_t)NTASI_SPMI_SID_VALID_MASK) != 0)
        return NTASI_SPMI_ERR_RANGE;

    uint32_t cmd = (((uint32_t)extra << NTASI_SPMI_CMD_EXTRA_SHIFT) &
                     (uint32_t)NTASI_SPMI_CMD_EXTRA_MASK) |
                   (uint32_t)NTASI_SPMI_CMD_ACTIVE_MASK |
                   (((uint32_t)sid << NTASI_SPMI_CMD_ADDR_SHIFT) &
                    (uint32_t)NTASI_SPMI_CMD_ADDR_MASK) |
                   (((uint32_t)opcode << NTASI_SPMI_CMD_OPCODE_SHIFT) &
                    (uint32_t)NTASI_SPMI_CMD_OPCODE_MASK);
    *cmd_out = cmd;
    return NTASI_SPMI_OK;
}

int ntasi_spmi_cmd_reset(uint8_t sid, uint32_t *cmd_out)
{
    return ntasi_spmi_cmd_encode(sid, (uint8_t)NTASI_SPMI_OPC_RESET, 0, cmd_out);
}

int ntasi_spmi_cmd_sleep(uint8_t sid, uint32_t *cmd_out)
{
    return ntasi_spmi_cmd_encode(sid, (uint8_t)NTASI_SPMI_OPC_SLEEP, 0, cmd_out);
}

int ntasi_spmi_cmd_shutdown(uint8_t sid, uint32_t *cmd_out)
{
    return ntasi_spmi_cmd_encode(sid, (uint8_t)NTASI_SPMI_OPC_SHUTDOWN, 0, cmd_out);
}

int ntasi_spmi_cmd_wakeup(uint8_t sid, uint32_t *cmd_out)
{
    return ntasi_spmi_cmd_encode(sid, (uint8_t)NTASI_SPMI_OPC_WAKEUP, 0, cmd_out);
}

int ntasi_spmi_cmd_reg0_write(uint8_t sid, uint8_t value, uint32_t *cmd_out)
{
    /* spmi.c:226-229: `if (value != (value & MASK(7))) return -SPMI_ERR_INVALID_PARAM;` */
    if (value > NTASI_SPMI_REG0_VALUE_MAX)
        return NTASI_SPMI_ERR_RANGE;

    uint8_t opcode = (uint8_t)((uint8_t)NTASI_SPMI_OPC_ZERO_WRITE | value);
    uint16_t extra = (uint16_t)((uint16_t)value << 8);
    return ntasi_spmi_cmd_encode(sid, opcode, extra, cmd_out);
}

int ntasi_spmi_cmd_ext_read(uint8_t sid, uint8_t reg, size_t len, uint32_t *cmd_out)
{
    /* spmi.c:235-238: `if (len < 1 || len > 16) return -SPMI_ERR_INVALID_PARAM;` */
    if (len < NTASI_SPMI_EXT_LEN_MIN || len > NTASI_SPMI_EXT_LEN_MAX)
        return NTASI_SPMI_ERR_RANGE;

    uint8_t opcode = (uint8_t)((uint8_t)NTASI_SPMI_OPC_EXT_READ | (uint8_t)(len - 1));
    return ntasi_spmi_cmd_encode(sid, opcode, reg, cmd_out);
}

int ntasi_spmi_cmd_ext_write(uint8_t sid, uint8_t reg, size_t len, uint32_t *cmd_out)
{
    /* spmi.c:244-247: `if (len < 1 || len > 16) return -SPMI_ERR_INVALID_PARAM;` */
    if (len < NTASI_SPMI_EXT_LEN_MIN || len > NTASI_SPMI_EXT_LEN_MAX)
        return NTASI_SPMI_ERR_RANGE;

    uint8_t opcode = (uint8_t)((uint8_t)NTASI_SPMI_OPC_EXT_WRITE | (uint8_t)(len - 1));
    return ntasi_spmi_cmd_encode(sid, opcode, reg, cmd_out);
}

int ntasi_spmi_cmd_ext_read_long(uint8_t sid, uint16_t reg, size_t len, uint32_t *cmd_out)
{
    /* spmi.c:253-256: `if (len < 1 || len > 8) return -SPMI_ERR_INVALID_PARAM;` */
    if (len < NTASI_SPMI_EXT_LONG_LEN_MIN || len > NTASI_SPMI_EXT_LONG_LEN_MAX)
        return NTASI_SPMI_ERR_RANGE;

    uint8_t opcode = (uint8_t)((uint8_t)NTASI_SPMI_OPC_EXT_READL | (uint8_t)(len - 1));
    return ntasi_spmi_cmd_encode(sid, opcode, reg, cmd_out);
}

int ntasi_spmi_cmd_ext_write_long(uint8_t sid, uint16_t reg, size_t len, uint32_t *cmd_out)
{
    /* spmi.c:262-265: `if (len < 1 || len > 8) return -SPMI_ERR_INVALID_PARAM;` */
    if (len < NTASI_SPMI_EXT_LONG_LEN_MIN || len > NTASI_SPMI_EXT_LONG_LEN_MAX)
        return NTASI_SPMI_ERR_RANGE;

    uint8_t opcode = (uint8_t)((uint8_t)NTASI_SPMI_OPC_EXT_WRITEL | (uint8_t)(len - 1));
    return ntasi_spmi_cmd_encode(sid, opcode, reg, cmd_out);
}

uint8_t ntasi_spmi_cmd_opcode(uint32_t cmd)
{
    return (uint8_t)((cmd & (uint32_t)NTASI_SPMI_CMD_OPCODE_MASK) >> NTASI_SPMI_CMD_OPCODE_SHIFT);
}

uint8_t ntasi_spmi_cmd_sid(uint32_t cmd)
{
    return (uint8_t)((cmd & (uint32_t)NTASI_SPMI_CMD_ADDR_MASK) >> NTASI_SPMI_CMD_ADDR_SHIFT);
}

uint16_t ntasi_spmi_cmd_extra(uint32_t cmd)
{
    return (uint16_t)((cmd & (uint32_t)NTASI_SPMI_CMD_EXTRA_MASK) >> NTASI_SPMI_CMD_EXTRA_SHIFT);
}

bool ntasi_spmi_cmd_active(uint32_t cmd)
{
    return (cmd & (uint32_t)NTASI_SPMI_CMD_ACTIVE_MASK) != 0;
}

uint8_t ntasi_spmi_reply_opcode(uint32_t reply)
{
    return (uint8_t)((reply & (uint32_t)NTASI_SPMI_REPLY_OPCODE_MASK) >> NTASI_SPMI_REPLY_OPCODE_SHIFT);
}

uint8_t ntasi_spmi_reply_sid(uint32_t reply)
{
    return (uint8_t)((reply & (uint32_t)NTASI_SPMI_REPLY_ADDR_MASK) >> NTASI_SPMI_REPLY_ADDR_SHIFT);
}

bool ntasi_spmi_reply_ack(uint32_t reply)
{
    return (reply & (uint32_t)NTASI_SPMI_REPLY_ACK_MASK) != 0;
}

uint16_t ntasi_spmi_reply_frame_parity(uint32_t reply)
{
    return (uint16_t)((reply & (uint32_t)NTASI_SPMI_REPLY_FRAME_PARITY_MASK) >>
                       NTASI_SPMI_REPLY_FRAME_PARITY_SHIFT);
}

bool ntasi_spmi_reply_matches(uint32_t reply, uint8_t sid, uint8_t opcode)
{
    /* spmi.c:181-185 */
    return ntasi_spmi_reply_opcode(reply) == opcode && ntasi_spmi_reply_sid(reply) == sid;
}

int ntasi_spmi_reply_check_frame(uint32_t reply, size_t len_out)
{
    /* spmi.c:149-152 */
    if (len_out > NTASI_SPMI_REPLY_LEN_MAX)
        return NTASI_SPMI_ERR_RANGE;

    /* spmi.c:197-198: FIELD_GET(reply_frame_parity_mask, reply) != MASK(len_out) */
    uint16_t want_parity = (uint16_t)(((uint32_t)1u << len_out) - 1u);
    if (ntasi_spmi_reply_frame_parity(reply) != want_parity)
        return NTASI_SPMI_ERR_BUS_IO;

    /* spmi.c:199-200: !len_out && !(reply & reply_ack_mask) */
    if (len_out == 0 && !ntasi_spmi_reply_ack(reply))
        return NTASI_SPMI_ERR_BUS_IO;

    return NTASI_SPMI_OK;
}

bool ntasi_spmi_status_rx_empty(const struct ntasi_spmi_regs *regs, uint32_t status)
{
    if (regs == NULL)
        return false;
    return (status & regs->status_rx_empty_mask) != 0;
}

bool ntasi_spmi_status_tx_empty(const struct ntasi_spmi_regs *regs, uint32_t status)
{
    if (regs == NULL)
        return false;
    return (status & regs->status_tx_empty_mask) != 0;
}

/* Lowest set bit of a contiguous mask = its FIELD_GET shift (same approach as
 * apple-dart-core's ntasi_dart_field_shift). */
static uint32_t field_shift(uint32_t mask)
{
    uint32_t shift = 0;

    if (mask == 0)
        return 0;
    while ((mask & 1u) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

uint8_t ntasi_spmi_status_rx_count(const struct ntasi_spmi_regs *regs, uint32_t status)
{
    if (regs == NULL)
        return 0;
    return (uint8_t)((status & regs->status_rx_count_mask) >> field_shift(regs->status_rx_count_mask));
}

uint8_t ntasi_spmi_status_tx_count(const struct ntasi_spmi_regs *regs, uint32_t status)
{
    if (regs == NULL)
        return 0;
    return (uint8_t)((status & regs->status_tx_count_mask) >> field_shift(regs->status_tx_count_mask));
}
