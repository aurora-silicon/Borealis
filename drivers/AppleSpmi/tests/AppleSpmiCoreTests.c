/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleSpmiCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-spmi: FAIL: %s\n", what);
        exit(1);
    }
}

/* Test-only: pack a synthetic reply word from its fields, using only the
 * REPLY_* masks AppleSpmiCore.h defines (spmi.c never builds a reply itself --
 * it only ever reads one back from hardware -- so this helper has no
 * counterpart in the library). */
static uint32_t build_reply(uint8_t sid, uint8_t opcode, bool ack, uint16_t frame_parity)
{
    uint32_t reply = ((uint32_t)opcode << NTASI_SPMI_REPLY_OPCODE_SHIFT) &
                      (uint32_t)NTASI_SPMI_REPLY_OPCODE_MASK;
    reply |= ((uint32_t)sid << NTASI_SPMI_REPLY_ADDR_SHIFT) & (uint32_t)NTASI_SPMI_REPLY_ADDR_MASK;
    reply |= ack ? (uint32_t)NTASI_SPMI_REPLY_ACK_MASK : 0;
    reply |= ((uint32_t)frame_parity << NTASI_SPMI_REPLY_FRAME_PARITY_SHIFT) &
             (uint32_t)NTASI_SPMI_REPLY_FRAME_PARITY_MASK;
    return reply;
}

static void test_masks(void)
{
    check(NTASI_SPMI_GENMASK(31, 16) == 0xFFFF0000ull, "GENMASK(31,16)");
    check(NTASI_SPMI_GENMASK(14, 8) == 0x00007F00ull, "GENMASK(14,8)");
    check(NTASI_SPMI_GENMASK(7, 0) == 0x000000FFull, "GENMASK(7,0)");
    check(NTASI_SPMI_GENMASK(23, 16) == 0x00FF0000ull, "GENMASK(23,16)");

    /* Command-word field layout, spmi.c:48-51 / :69-72 (generation-invariant). */
    check(NTASI_SPMI_CMD_EXTRA_MASK == 0xFFFF0000ull, "cmd_extra_mask");
    check(NTASI_SPMI_CMD_ACTIVE_MASK == 0x00008000ull, "cmd_active_mask");
    check(NTASI_SPMI_CMD_ADDR_MASK == 0x00007F00ull, "cmd_addr_mask");
    check(NTASI_SPMI_CMD_OPCODE_MASK == 0x000000FFull, "cmd_opcode_mask");

    /* Reply-word field layout, spmi.c:53-56 / :74-77 (generation-invariant). */
    check(NTASI_SPMI_REPLY_FRAME_PARITY_MASK == 0xFFFF0000ull, "reply_frame_parity_mask");
    check(NTASI_SPMI_REPLY_ACK_MASK == 0x00008000ull, "reply_ack_mask");
    check(NTASI_SPMI_REPLY_ADDR_MASK == 0x00007F00ull, "reply_addr_mask");
    check(NTASI_SPMI_REPLY_OPCODE_MASK == 0x000000FFull, "reply_opcode_mask");

    /* raw_command()'s narrower SID check, spmi.c:145-148: MASK(4) = 0xF, even
     * though CMD_ADDR_MASK/REPLY_ADDR_MASK are 7 bits wide. */
    check(NTASI_SPMI_SID_VALID_MASK == 0x0Fu, "sid valid mask");

    /* Opcode/command-type constants, spmi.c:7-20, verbatim. */
    check(NTASI_SPMI_OPC_RESET == 0x10u, "OPC_RESET");
    check(NTASI_SPMI_OPC_SLEEP == 0x11u, "OPC_SLEEP");
    check(NTASI_SPMI_OPC_SHUTDOWN == 0x12u, "OPC_SHUTDOWN");
    check(NTASI_SPMI_OPC_WAKEUP == 0x13u, "OPC_WAKEUP");
    check(NTASI_SPMI_OPC_SLAVE_DESC == 0x1Cu, "OPC_SLAVE_DESC");
    check(NTASI_SPMI_OPC_EXT_WRITE == 0x00u, "OPC_EXT_WRITE");
    check(NTASI_SPMI_OPC_EXT_READ == 0x20u, "OPC_EXT_READ");
    check(NTASI_SPMI_OPC_EXT_WRITEL == 0x30u, "OPC_EXT_WRITEL");
    check(NTASI_SPMI_OPC_EXT_READL == 0x38u, "OPC_EXT_READL");
    check(NTASI_SPMI_OPC_WRITE == 0x40u, "OPC_WRITE");
    check(NTASI_SPMI_OPC_READ == 0x60u, "OPC_READ");
    check(NTASI_SPMI_OPC_ZERO_WRITE == 0x80u, "OPC_ZERO_WRITE");

    /* Per-family range limits, spmi.c's own checks. */
    check(NTASI_SPMI_REG0_VALUE_MAX == 0x7Fu, "REG0_VALUE_MAX");
    check(NTASI_SPMI_EXT_LEN_MIN == 1u && NTASI_SPMI_EXT_LEN_MAX == 16u, "EXT_LEN range");
    check(NTASI_SPMI_EXT_LONG_LEN_MIN == 1u && NTASI_SPMI_EXT_LONG_LEN_MAX == 8u,
          "EXT_LONG_LEN range");
    check(NTASI_SPMI_REPLY_LEN_MAX == 16u, "REPLY_LEN_MAX");

    /* Per-generation register map, spmi.c:43-83. */
    check(ntasi_spmi_regs_gen1.status_offset == 0x00, "gen1 status_offset");
    check(ntasi_spmi_regs_gen1.cmd_offset == 0x04, "gen1 cmd_offset");
    check(ntasi_spmi_regs_gen1.reply_offset == 0x08, "gen1 reply_offset");
    check(ntasi_spmi_regs_gen1.status_rx_empty_mask == 0x01000000u, "gen1 rx_empty (BIT 24)");
    check(ntasi_spmi_regs_gen1.status_rx_count_mask == 0x00FF0000u, "gen1 rx_count");
    check(ntasi_spmi_regs_gen1.status_tx_empty_mask == 0x00000100u, "gen1 tx_empty (BIT 8)");
    check(ntasi_spmi_regs_gen1.status_tx_count_mask == 0x000000FFu, "gen1 tx_count");

    check(ntasi_spmi_regs_gen4.status_offset == 0x200, "gen4 status_offset");
    check(ntasi_spmi_regs_gen4.cmd_offset == 0x210, "gen4 cmd_offset");
    check(ntasi_spmi_regs_gen4.reply_offset == 0x220, "gen4 reply_offset");
    check(ntasi_spmi_regs_gen4.status_rx_empty_mask == 0x40000000u, "gen4 rx_empty (BIT 30)");
    check(ntasi_spmi_regs_gen4.status_rx_count_mask == 0x00FF0000u, "gen4 rx_count");
    check(ntasi_spmi_regs_gen4.status_tx_empty_mask == 0x00004000u, "gen4 tx_empty (BIT 14)");
    check(ntasi_spmi_regs_gen4.status_tx_count_mask == 0x000000FFu, "gen4 tx_count");
}

static void test_cmd_word_low_level(void)
{
    uint32_t cmd = 0;

    /* raw_command(), spmi.c:164-167: exact word for sid=3, opcode=0x20, extra=0x55. */
    check(ntasi_spmi_cmd_encode(3, 0x20, 0x0055, &cmd) == NTASI_SPMI_OK, "encode ok");
    check(cmd == (0x00550000u | 0x8000u | (3u << 8) | 0x20u), "cmd word literal");
    check(cmd == 0x00558320u, "cmd word literal (hex)");

    /* ACTIVE bit (spmi.c:49/:70) is unconditionally set on every command. */
    check(ntasi_spmi_cmd_active(cmd), "active bit set");
    check(ntasi_spmi_cmd_sid(cmd) == 3, "sid round-trip");
    check(ntasi_spmi_cmd_opcode(cmd) == 0x20, "opcode round-trip");
    check(ntasi_spmi_cmd_extra(cmd) == 0x0055, "extra round-trip");

    check(ntasi_spmi_cmd_encode(0, 0, 0, NULL) == NTASI_SPMI_ERR_ARGUMENT, "null cmd_out");
}

static void test_cmd_sid_rejection(void)
{
    uint32_t cmd = 0;

    /* spmi.c:145-148: sid must be 0..15. */
    check(ntasi_spmi_cmd_encode(15, NTASI_SPMI_OPC_RESET, 0, &cmd) == NTASI_SPMI_OK, "sid 15 ok");
    check(ntasi_spmi_cmd_sid(cmd) == 15, "sid 15 round-trip");

    check(ntasi_spmi_cmd_encode(16, NTASI_SPMI_OPC_RESET, 0, &cmd) == NTASI_SPMI_ERR_RANGE,
          "sid 16 rejected");

    /* sid=100 fits CMD_ADDR_MASK (7 bits, 0..127) but must still be rejected --
     * the field is wider than the protocol-valid range, exactly the DART-style
     * "reject, don't truncate" case. */
    check(ntasi_spmi_cmd_encode(100, NTASI_SPMI_OPC_RESET, 0, &cmd) == NTASI_SPMI_ERR_RANGE,
          "sid 100 rejected despite fitting the 7-bit ADDR field");
}

static void test_simple_commands(void)
{
    uint32_t cmd = 0;

    /* spmi_send_reset/sleep/shutdown/wakeup, spmi.c:204-222: opcode only, extra=0. */
    check(ntasi_spmi_cmd_reset(5, &cmd) == NTASI_SPMI_OK, "reset ok");
    check(ntasi_spmi_cmd_opcode(cmd) == NTASI_SPMI_OPC_RESET && ntasi_spmi_cmd_sid(cmd) == 5 &&
              ntasi_spmi_cmd_extra(cmd) == 0,
          "reset fields");

    check(ntasi_spmi_cmd_sleep(5, &cmd) == NTASI_SPMI_OK, "sleep ok");
    check(ntasi_spmi_cmd_opcode(cmd) == NTASI_SPMI_OPC_SLEEP, "sleep opcode");

    check(ntasi_spmi_cmd_shutdown(5, &cmd) == NTASI_SPMI_OK, "shutdown ok");
    check(ntasi_spmi_cmd_opcode(cmd) == NTASI_SPMI_OPC_SHUTDOWN, "shutdown opcode");

    check(ntasi_spmi_cmd_wakeup(5, &cmd) == NTASI_SPMI_OK, "wakeup ok");
    check(ntasi_spmi_cmd_opcode(cmd) == NTASI_SPMI_OPC_WAKEUP, "wakeup opcode");

    check(ntasi_spmi_cmd_reset(16, &cmd) == NTASI_SPMI_ERR_RANGE, "reset rejects bad sid");
}

static void test_reg0_write(void)
{
    uint32_t cmd = 0;

    /* spmi_reg0_write(), spmi.c:224-231: opcode = OPC_ZERO_WRITE|value, extra = value<<8. */
    check(ntasi_spmi_cmd_reg0_write(2, 0x00, &cmd) == NTASI_SPMI_OK, "reg0 value 0 ok");
    check(ntasi_spmi_cmd_opcode(cmd) == NTASI_SPMI_OPC_ZERO_WRITE, "reg0 opcode value 0");
    check(ntasi_spmi_cmd_extra(cmd) == 0, "reg0 extra value 0");

    check(ntasi_spmi_cmd_reg0_write(2, 0x7F, &cmd) == NTASI_SPMI_OK, "reg0 value 127 (max) ok");
    check(ntasi_spmi_cmd_opcode(cmd) == (NTASI_SPMI_OPC_ZERO_WRITE | 0x7Fu), "reg0 opcode value 127");
    check(ntasi_spmi_cmd_extra(cmd) == (0x7Fu << 8), "reg0 extra value 127");
    check(ntasi_spmi_cmd_sid(cmd) == 2, "reg0 sid round-trip");

    /* spmi.c:226-229: value must fit MASK(7) = 0..127. */
    check(ntasi_spmi_cmd_reg0_write(2, 0x80, &cmd) == NTASI_SPMI_ERR_RANGE,
          "reg0 value 128 rejected (7-bit overflow)");
    check(ntasi_spmi_cmd_reg0_write(2, 0xFF, &cmd) == NTASI_SPMI_ERR_RANGE, "reg0 value 255 rejected");
}

static void test_ext_short(void)
{
    uint32_t cmd_r = 0, cmd_w = 0;

    /* spmi_ext_read/spmi_ext_write, spmi.c:233-249, several (sid,reg,len). */
    struct {
        uint8_t sid, reg;
        size_t len;
    } cases[] = {
        {0, 0x00, 1}, {5, 0x42, 4}, {15, 0xFF, 16}, {9, 0x10, 8},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        check(ntasi_spmi_cmd_ext_read(cases[i].sid, cases[i].reg, cases[i].len, &cmd_r) ==
                  NTASI_SPMI_OK,
              "ext_read encode ok");
        check(ntasi_spmi_cmd_opcode(cmd_r) ==
                  (uint8_t)(NTASI_SPMI_OPC_EXT_READ | (uint8_t)(cases[i].len - 1)),
              "ext_read opcode = OPC_EXT_READ | (len-1)");
        check(ntasi_spmi_cmd_extra(cmd_r) == cases[i].reg, "ext_read extra = reg");
        check(ntasi_spmi_cmd_sid(cmd_r) == cases[i].sid, "ext_read sid round-trip");
        check(ntasi_spmi_cmd_active(cmd_r), "ext_read active bit");

        check(ntasi_spmi_cmd_ext_write(cases[i].sid, cases[i].reg, cases[i].len, &cmd_w) ==
                  NTASI_SPMI_OK,
              "ext_write encode ok");
        check(ntasi_spmi_cmd_opcode(cmd_w) ==
                  (uint8_t)(NTASI_SPMI_OPC_EXT_WRITE | (uint8_t)(cases[i].len - 1)),
              "ext_write opcode = OPC_EXT_WRITE | (len-1)");
        check(ntasi_spmi_cmd_extra(cmd_w) == cases[i].reg, "ext_write extra = reg");
    }

    /* spmi.c:235-238 / :244-247: len must be 1..16. */
    uint32_t cmd = 0;
    check(ntasi_spmi_cmd_ext_read(0, 0, 0, &cmd) == NTASI_SPMI_ERR_RANGE, "ext_read len 0 rejected");
    check(ntasi_spmi_cmd_ext_read(0, 0, 17, &cmd) == NTASI_SPMI_ERR_RANGE, "ext_read len 17 rejected");
    check(ntasi_spmi_cmd_ext_write(0, 0, 0, &cmd) == NTASI_SPMI_ERR_RANGE, "ext_write len 0 rejected");
    check(ntasi_spmi_cmd_ext_write(0, 0, 17, &cmd) == NTASI_SPMI_ERR_RANGE, "ext_write len 17 rejected");
}

static void test_ext_long(void)
{
    uint32_t cmd_r = 0, cmd_w = 0;

    /* spmi_ext_read_long/spmi_ext_write_long, spmi.c:251-267, 16-bit reg. */
    struct {
        uint8_t sid;
        uint16_t reg;
        size_t len;
    } cases[] = {
        {0, 0x0000, 1}, {5, 0x1234, 4}, {15, 0xFFFF, 8}, {9, 0x0100, 2},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        check(ntasi_spmi_cmd_ext_read_long(cases[i].sid, cases[i].reg, cases[i].len, &cmd_r) ==
                  NTASI_SPMI_OK,
              "ext_read_long encode ok");
        check(ntasi_spmi_cmd_opcode(cmd_r) ==
                  (uint8_t)(NTASI_SPMI_OPC_EXT_READL | (uint8_t)(cases[i].len - 1)),
              "ext_read_long opcode = OPC_EXT_READL | (len-1)");
        check(ntasi_spmi_cmd_extra(cmd_r) == cases[i].reg, "ext_read_long extra = reg (16-bit)");

        check(ntasi_spmi_cmd_ext_write_long(cases[i].sid, cases[i].reg, cases[i].len, &cmd_w) ==
                  NTASI_SPMI_OK,
              "ext_write_long encode ok");
        check(ntasi_spmi_cmd_opcode(cmd_w) ==
                  (uint8_t)(NTASI_SPMI_OPC_EXT_WRITEL | (uint8_t)(cases[i].len - 1)),
              "ext_write_long opcode = OPC_EXT_WRITEL | (len-1)");
        check(ntasi_spmi_cmd_extra(cmd_w) == cases[i].reg, "ext_write_long extra = reg (16-bit)");
    }

    /* spmi.c:253-256 / :262-265: len must be 1..8. */
    uint32_t cmd = 0;
    check(ntasi_spmi_cmd_ext_read_long(0, 0, 0, &cmd) == NTASI_SPMI_ERR_RANGE,
          "ext_read_long len 0 rejected");
    check(ntasi_spmi_cmd_ext_read_long(0, 0, 9, &cmd) == NTASI_SPMI_ERR_RANGE,
          "ext_read_long len 9 rejected");
    check(ntasi_spmi_cmd_ext_write_long(0, 0, 0, &cmd) == NTASI_SPMI_ERR_RANGE,
          "ext_write_long len 0 rejected");
    check(ntasi_spmi_cmd_ext_write_long(0, 0, 9, &cmd) == NTASI_SPMI_ERR_RANGE,
          "ext_write_long len 9 rejected");
}

static void test_reply_decode(void)
{
    /* raw_command()'s reply read-back, spmi.c:179-200. */
    uint32_t reply = build_reply(/*sid=*/7, /*opcode=*/NTASI_SPMI_OPC_EXT_READ | 3, /*ack=*/true,
                                  /*frame_parity=*/0x000F);
    check(ntasi_spmi_reply_sid(reply) == 7, "reply sid");
    check(ntasi_spmi_reply_opcode(reply) == (NTASI_SPMI_OPC_EXT_READ | 3), "reply opcode");
    check(ntasi_spmi_reply_ack(reply), "reply ack set");
    check(ntasi_spmi_reply_frame_parity(reply) == 0x000F, "reply frame parity");

    /* spmi.c:181-185: opcode/sid match check. */
    check(ntasi_spmi_reply_matches(reply, 7, NTASI_SPMI_OPC_EXT_READ | 3), "reply matches");
    check(!ntasi_spmi_reply_matches(reply, 8, NTASI_SPMI_OPC_EXT_READ | 3), "reply sid mismatch");
    check(!ntasi_spmi_reply_matches(reply, 7, NTASI_SPMI_OPC_EXT_READ | 4), "reply opcode mismatch");

    /* spmi.c:197-198: FIELD_GET(reply_frame_parity_mask, reply) != MASK(len_out). len=4 -> MASK(4)=0xF. */
    check(ntasi_spmi_reply_check_frame(reply, 4) == NTASI_SPMI_OK, "frame parity matches len 4");
    check(ntasi_spmi_reply_check_frame(reply, 3) == NTASI_SPMI_ERR_BUS_IO,
          "frame parity mismatch for len 3");

    /* spmi.c:199-200: zero-length reply must have ACK set. */
    uint32_t ack_reply = build_reply(1, NTASI_SPMI_OPC_RESET, true, 0x0000);
    check(ntasi_spmi_reply_check_frame(ack_reply, 0) == NTASI_SPMI_OK, "zero-len ack ok");

    uint32_t noack_reply = build_reply(1, NTASI_SPMI_OPC_RESET, false, 0x0000);
    check(ntasi_spmi_reply_check_frame(noack_reply, 0) == NTASI_SPMI_ERR_BUS_IO,
          "zero-len no-ack rejected");

    /* spmi.c:149-152: reply payload length is capped at 16. */
    check(ntasi_spmi_reply_check_frame(reply, 17) == NTASI_SPMI_ERR_RANGE, "len_out 17 rejected");

    /* Full 16-byte payload: MASK(16) = 0xFFFF, fills the entire 16-bit field. */
    uint32_t full_reply = build_reply(1, NTASI_SPMI_OPC_EXT_READ | 15, true, 0xFFFF);
    check(ntasi_spmi_reply_check_frame(full_reply, 16) == NTASI_SPMI_OK, "full 16-byte frame ok");
}

static void test_status_decode(void)
{
    /* gen1: RX_EMPTY=BIT(24), RX_COUNT=bits[23:16], TX_EMPTY=BIT(8), TX_COUNT=bits[7:0]. */
    uint32_t status_gen1 = 0x01000000u /* RX_EMPTY */ | (0x05u << 16) /* RX_COUNT=5 */ |
                            (0x03u) /* TX_COUNT=3, TX_EMPTY clear */;
    check(ntasi_spmi_status_rx_empty(&ntasi_spmi_regs_gen1, status_gen1), "gen1 rx empty");
    check(!ntasi_spmi_status_tx_empty(&ntasi_spmi_regs_gen1, status_gen1), "gen1 tx not empty");
    check(ntasi_spmi_status_rx_count(&ntasi_spmi_regs_gen1, status_gen1) == 5, "gen1 rx count");
    check(ntasi_spmi_status_tx_count(&ntasi_spmi_regs_gen1, status_gen1) == 3, "gen1 tx count");

    /* gen4: RX_EMPTY=BIT(30), TX_EMPTY=BIT(14) -- different bit positions than gen1. */
    uint32_t status_gen4 = 0x40000000u /* RX_EMPTY */ | 0x00004000u /* TX_EMPTY */ |
                            (0x07u << 16) /* RX_COUNT=7 */ | 0x02u /* TX_COUNT=2 */;
    check(ntasi_spmi_status_rx_empty(&ntasi_spmi_regs_gen4, status_gen4), "gen4 rx empty");
    check(ntasi_spmi_status_tx_empty(&ntasi_spmi_regs_gen4, status_gen4), "gen4 tx empty");
    check(ntasi_spmi_status_rx_count(&ntasi_spmi_regs_gen4, status_gen4) == 7, "gen4 rx count");
    check(ntasi_spmi_status_tx_count(&ntasi_spmi_regs_gen4, status_gen4) == 2, "gen4 tx count");

    /* The SAME raw status word means something different across generations:
     * gen1's RX_EMPTY bit (24) is not gen4's RX_EMPTY bit (30), so a word
     * built for one generation must not be (mis)read with the other's masks. */
    check(!ntasi_spmi_status_rx_empty(&ntasi_spmi_regs_gen4, status_gen1),
          "gen1 status word is not rx-empty under gen4 masks");
    check(!ntasi_spmi_status_rx_empty(&ntasi_spmi_regs_gen1, status_gen4),
          "gen4 status word is not rx-empty under gen1 masks (bit 24 clear in status_gen4)");

    check(!ntasi_spmi_status_rx_empty(NULL, status_gen1), "NULL regs rx_empty defaults false");
    check(ntasi_spmi_status_rx_count(NULL, status_gen1) == 0, "NULL regs rx_count defaults 0");
}

int main(void)
{
    test_masks();
    test_cmd_word_low_level();
    test_cmd_sid_rejection();
    test_simple_commands();
    test_reg0_write();
    test_ext_short();
    test_ext_long();
    test_reply_decode();
    test_status_decode();
    printf("apple-spmi: command/reply/status codec contract passed\n");
    return 0;
}
