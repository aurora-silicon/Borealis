/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleTypeCCore.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-tps6598x: FAIL: %s\n", what);
        exit(1);
    }
}

/* Register addresses, tps6598x.c:13-19, pinned against literal hex -- not
 * just against the #define (the header's own _Static_asserts already do
 * that at compile time; this re-checks at runtime against independent
 * literals so a header edit can't silently move both together). */
static void test_register_addresses(void)
{
    check(NTASI_TPS6598X_REG_MODE == 0x03u, "TPS_REG_MODE == 0x03");
    check(NTASI_TPS6598X_REG_CMD1 == 0x08u, "TPS_REG_CMD1 == 0x08");
    check(NTASI_TPS6598X_REG_DATA1 == 0x09u, "TPS_REG_DATA1 == 0x09");
    check(NTASI_TPS6598X_REG_INT_EVENT1 == 0x14u, "TPS_REG_INT_EVENT1 == 0x14");
    check(NTASI_TPS6598X_REG_INT_MASK1 == 0x16u, "TPS_REG_INT_MASK1 == 0x16");
    check(NTASI_TPS6598X_REG_INT_CLEAR1 == 0x18u, "TPS_REG_INT_CLEAR1 == 0x18");
    check(NTASI_TPS6598X_REG_POWER_STATE == 0x20u, "TPS_REG_POWER_STATE == 0x20");

    /* CMD1 and DATA1 are adjacent (tps6598x_command writes DATA1 then
     * CMD1, tps6598x.c:139-144) -- a fact worth pinning on its own. */
    check(NTASI_TPS6598X_REG_DATA1 == NTASI_TPS6598X_REG_CMD1 + 1,
          "DATA1 immediately follows CMD1");

    check(NTASI_TPS6598X_IRQ_WIDTH == 9u, "CD3218B12_IRQ_WIDTH == 9");
}

/* CMD1 sentinel and MODE_DBMA, tps6598x.c:20-21, against literal hex. */
static void test_sentinel_constants(void)
{
    check(NTASI_TPS6598X_CMD_INVALID == 0x444d4321u, "TPS_CMD_INVALID == 0x444d4321");
    check(NTASI_TPS6598X_MODE_DBMA == 0x614d4244u, "TPS_MODE_DBMA == 0x614d4244");
}

/*
 * 4CC codec round-trip in the exact byte order tps6598x.c uses: LE, cmd[0]
 * is the least significant byte. Confirmed (not guessed) from
 * TPS_MODE_DBMA / TPS_CMD_INVALID -- see apple_tps6598x.h.
 */
static void test_codec_byte_order(void)
{
    /* "DBMa" -> TPS_MODE_DBMA, built explicitly in tps6598x.c:21 with
     * 'D' in bits[7:0] .. 'a' in bits[31:24]. */
    check(ntasi_tps6598x_cmd_encode("DBMa") == 0x614d4244u, "\"DBMa\" -> 0x614d4244 (LE)");
    check(ntasi_tps6598x_cmd_encode("DBMa") == NTASI_TPS6598X_MODE_DBMA,
          "encode(\"DBMa\") matches TPS_MODE_DBMA");

    /* "!CMD" -> TPS_CMD_INVALID, per the tps6598x.c:20 comment "as LE u32". */
    check(ntasi_tps6598x_cmd_encode("!CMD") == 0x444d4321u, "\"!CMD\" -> 0x444d4321 (LE)");
    check(ntasi_tps6598x_cmd_encode("!CMD") == NTASI_TPS6598X_CMD_INVALID,
          "encode(\"!CMD\") matches TPS_CMD_INVALID");

    /* Decode is the exact inverse. */
    char out[4];
    ntasi_tps6598x_cmd_decode(0x614d4244u, out);
    check(memcmp(out, "DBMa", 4) == 0, "0x614d4244 -> \"DBMa\"");
    ntasi_tps6598x_cmd_decode(0x444d4321u, out);
    check(memcmp(out, "!CMD", 4) == 0, "0x444d4321 -> \"!CMD\"");

    /* Round-trip every byte position independently, including a high-bit-set
     * byte, ruling out sign-extension bugs from `char` being signed. */
    static const unsigned char raw[4] = {0x80, 0x01, 0xFE, 0x7F};
    char raw_chars[4];
    for (int i = 0; i < 4; i++)
        raw_chars[i] = (char)raw[i];
    uint32_t encoded = ntasi_tps6598x_cmd_encode(raw_chars);
    /* LE: raw[0] -> bits[7:0] .. raw[3] -> bits[31:24]. */
    check(encoded == 0x7FFE0180u, "high-bit-set byte round-trip encode (LE)");
    char decoded[4];
    ntasi_tps6598x_cmd_decode(encoded, decoded);
    for (int i = 0; i < 4; i++)
        check((unsigned char)decoded[i] == raw[i], "high-bit-set byte round-trip decode");

    /* Full string -> u32 -> string round-trip for every named command. */
    static const char *cmds[] = {"SSPS", "LOCK", "Gaid", "DBMa", "DVEn"};
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        uint32_t u = ntasi_tps6598x_cmd_encode(cmds[i]);
        char back[4];
        ntasi_tps6598x_cmd_decode(u, back);
        check(memcmp(back, cmds[i], 4) == 0, "command round-trip u32->string");
    }
}

/*
 * Named command 4CCs: every command string tps6598x.c itself constructs
 * (tps6598x.c:264,295,296,300,307,319,326,327), pinned to both the literal
 * expected hex and the codec's own encoding of the exact source literal.
 */
static void test_named_commands(void)
{
    check(NTASI_TPS6598X_CMD_SSPS == 0x53505353u, "CMD_SSPS literal");
    check(NTASI_TPS6598X_CMD_SSPS == ntasi_tps6598x_cmd_encode("SSPS"), "CMD_SSPS == encode(\"SSPS\")");

    check(NTASI_TPS6598X_CMD_LOCK == 0x4b434f4cu, "CMD_LOCK literal");
    check(NTASI_TPS6598X_CMD_LOCK == ntasi_tps6598x_cmd_encode("LOCK"), "CMD_LOCK == encode(\"LOCK\")");

    /* Note the mixed case, exactly as tps6598x.c:296 spells it. */
    check(NTASI_TPS6598X_CMD_GAID == 0x64696147u, "CMD_GAID literal");
    check(NTASI_TPS6598X_CMD_GAID == ntasi_tps6598x_cmd_encode("Gaid"), "CMD_GAID == encode(\"Gaid\")");
    check(NTASI_TPS6598X_CMD_GAID != ntasi_tps6598x_cmd_encode("GAID"),
          "CMD_GAID is \"Gaid\", not all-caps \"GAID\"");

    check(NTASI_TPS6598X_CMD_DBMA == 0x614d4244u, "CMD_DBMA literal");
    check(NTASI_TPS6598X_CMD_DBMA == ntasi_tps6598x_cmd_encode("DBMa"), "CMD_DBMA == encode(\"DBMa\")");
    check(NTASI_TPS6598X_CMD_DBMA == NTASI_TPS6598X_MODE_DBMA, "CMD_DBMA == MODE_DBMA (same LE pack)");

    check(NTASI_TPS6598X_CMD_DVEN == 0x6e455644u, "CMD_DVEN literal");
    check(NTASI_TPS6598X_CMD_DVEN == ntasi_tps6598x_cmd_encode("DVEn"), "CMD_DVEN == encode(\"DVEn\")");

    /* All five are distinct 4CCs. */
    const uint32_t all[] = {NTASI_TPS6598X_CMD_SSPS, NTASI_TPS6598X_CMD_LOCK, NTASI_TPS6598X_CMD_GAID,
                             NTASI_TPS6598X_CMD_DBMA, NTASI_TPS6598X_CMD_DVEN};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        for (size_t j = i + 1; j < sizeof(all) / sizeof(all[0]); j++)
            check(all[i] != all[j], "named commands are pairwise distinct");
}

/* Command-response low-nibble decode: `out & 0xf`, tps6598x.c:301,308,320. */
static void test_cmd_result_decode(void)
{
    check(ntasi_tps6598x_cmd_result(0x00) == 0x0, "result(0x00) == 0");
    check(ntasi_tps6598x_cmd_ok(0x00), "0x00 is ok");

    /* High nibble is not part of the result code -- only bits[3:0]. */
    check(ntasi_tps6598x_cmd_result(0xF0) == 0x0, "result(0xF0) == 0 (high nibble ignored)");
    check(ntasi_tps6598x_cmd_ok(0xF0), "0xF0 is ok (result nibble clear)");

    check(ntasi_tps6598x_cmd_result(0x01) == 0x1, "result(0x01) == 1");
    check(!ntasi_tps6598x_cmd_ok(0x01), "0x01 is not ok");

    check(ntasi_tps6598x_cmd_result(0xFF) == 0xF, "result(0xFF) == 0xF");
    check(!ntasi_tps6598x_cmd_ok(0xFF), "0xFF is not ok");
}

/*
 * CMD1 status-word classification, mirroring both of tps6598x.c's read
 * sites (tps6598x_command's poll loop, tps6598x.c:147-154; and
 * tps6598x_cmd_status, tps6598x.c:164-182).
 */
static void test_cmd1_status(void)
{
    check(ntasi_tps6598x_cmd1_status(0) == NTASI_TPS6598X_CMD1_IDLE, "cmd1(0) == IDLE");
    check(ntasi_tps6598x_cmd1_status(NTASI_TPS6598X_CMD_INVALID) == NTASI_TPS6598X_CMD1_INVALID,
          "cmd1(TPS_CMD_INVALID) == INVALID");

    /* Any other nonzero value -- e.g. the still-pending issued 4CC itself,
     * as tps6598x_command's poll loop would observe mid-command -- is
     * PENDING, not IDLE and not INVALID. */
    check(ntasi_tps6598x_cmd1_status(NTASI_TPS6598X_CMD_LOCK) == NTASI_TPS6598X_CMD1_PENDING,
          "cmd1(CMD_LOCK, mid-command) == PENDING");
    check(ntasi_tps6598x_cmd1_status(1) == NTASI_TPS6598X_CMD1_PENDING, "cmd1(1) == PENDING");
    check(ntasi_tps6598x_cmd1_status(0xFFFFFFFFu) == NTASI_TPS6598X_CMD1_PENDING,
          "cmd1(0xFFFFFFFF) == PENDING");

    /* INVALID takes priority over "just some nonzero value" even though
     * TPS_CMD_INVALID is itself nonzero -- tps6598x.c checks
     * `cmd_status == TPS_CMD_INVALID` before `cmd_status != 0`
     * (tps6598x.c:151-154), so the enum must too. */
    check(NTASI_TPS6598X_CMD_INVALID != 0, "sanity: TPS_CMD_INVALID is nonzero");
    check(ntasi_tps6598x_cmd1_status(NTASI_TPS6598X_CMD_INVALID) != NTASI_TPS6598X_CMD1_PENDING,
          "INVALID is classified as INVALID, not PENDING, despite being nonzero");
}

static void test_cd321x_transport_decode(void)
{
    const uint32_t plug = NTASI_TPS_STATUS_PLUG_PRESENT;
    const uint32_t data = NTASI_TPS_DATA_CONNECTION;

    check(ntasi_cd321x_transport(0, 0) == NTASI_TYPEC_TRANSPORT_DISCONNECTED,
          "no plug is disconnected");
    check(ntasi_cd321x_transport(plug, 0) == NTASI_TYPEC_TRANSPORT_SAFE,
          "attached without data is safe mode");
    check(ntasi_cd321x_transport(plug, data | NTASI_TPS_DATA_USB3) ==
              NTASI_TYPEC_TRANSPORT_USB,
          "plain USB3 transport");
    check(ntasi_cd321x_transport(plug, data | NTASI_TPS_DATA_DP) ==
              NTASI_TYPEC_TRANSPORT_DISPLAYPORT,
          "DisplayPort transport");
    check(ntasi_cd321x_transport(plug, data | NTASI_TPS_DATA_TBT) ==
              NTASI_TYPEC_TRANSPORT_THUNDERBOLT,
          "Thunderbolt transport");
    check(ntasi_cd321x_transport(plug, data | NTASI_CD321X_DATA_USB4) ==
              NTASI_TYPEC_TRANSPORT_USB4,
          "USB4 transport");
    check(ntasi_cd321x_transport(
              plug, data | NTASI_TPS_DATA_DP | NTASI_CD321X_DATA_USB4) ==
              NTASI_TYPEC_TRANSPORT_AMBIGUOUS,
          "contradictory modal flags fail closed");
}

static void test_cd321x_dp_pin_decode(void)
{
    uint32_t base = NTASI_TPS_DATA_CONNECTION | NTASI_TPS_DATA_DP;

    check(ntasi_cd321x_dp_pin_assignment(base) == NTASI_DP_PIN_E,
          "DP pin E");
    check(ntasi_cd321x_dp_pin_assignment(base | NTASI_TPS_DATA_USB3) ==
              NTASI_DP_PIN_F,
          "DP pin F");
    check(ntasi_cd321x_dp_pin_assignment(base | (1u << 10)) == NTASI_DP_PIN_C,
          "DP pin C");
    check(ntasi_cd321x_dp_pin_assignment(
              base | (1u << 10) | NTASI_TPS_DATA_USB3) == NTASI_DP_PIN_D,
          "DP pin D");
    check(ntasi_cd321x_dp_pin_assignment(base | (2u << 10)) == NTASI_DP_PIN_A,
          "DP pin A");
    check(ntasi_cd321x_dp_pin_assignment(base | (3u << 10)) == NTASI_DP_PIN_B,
          "DP pin B");
    check(ntasi_cd321x_dp_pin_assignment(base | (2u << 10) |
                                          NTASI_TPS_DATA_USB3) == -1,
          "reserved DP assignment rejected");
    check(ntasi_cd321x_dp_pin_assignment(NTASI_TPS_DATA_DP) == -1,
          "DP without a data connection rejected");
}

static void test_apple_cable_info_codec(void)
{
    uint32_t info = 0;

    check(ntasi_apple_cable_info_encode(NTASI_TYPEC_TRANSPORT_USB4, true,
                                         0, 0, 0, &info) == 0,
          "USB4 cable info encodes");
    check(info == (NTASI_APPLE_CABLE_PRESENT | NTASI_APPLE_CABLE_ACTIVE |
                   NTASI_APPLE_CABLE_REVERSE),
          "USB4 cable info carries active and orientation");

    check(ntasi_apple_cable_info_encode(
              NTASI_TYPEC_TRANSPORT_THUNDERBOLT, false,
              NTASI_TBT_DEVICE_ADAPTER_TBT3,
              NTASI_TBT_CABLE_SPEED_10_20_GBPS |
                  NTASI_TBT_CABLE_LINK_TRAINING,
              NTASI_TBT_ENTER_ACTIVE_CABLE, &info) == 0,
          "Thunderbolt cable info encodes");
    check(info == (NTASI_APPLE_CABLE_PRESENT | NTASI_APPLE_CABLE_TBT2_3 |
                   NTASI_APPLE_CABLE_20_GBPS |
                   NTASI_APPLE_CABLE_LINK_TRAINING |
                   NTASI_APPLE_CABLE_ACTIVE),
          "Thunderbolt cable capabilities preserved");

    check(ntasi_apple_cable_info_encode(NTASI_TYPEC_TRANSPORT_THUNDERBOLT,
                                         false, 0, 0, 0, &info) == 0,
          "legacy Thunderbolt cable info encodes");
    check((info & NTASI_APPLE_CABLE_LEGACY_ADAPTER) != 0,
          "legacy adapter bit is set");
    check(ntasi_apple_cable_info_encode(NTASI_TYPEC_TRANSPORT_USB, false,
                                         0, 0, 0, &info) == -1,
          "non-tunneled transports cannot create ACIO cable info");
    check(ntasi_apple_cable_info_encode(NTASI_TYPEC_TRANSPORT_USB4, false,
                                         0, 0, 0, NULL) == -1,
          "null cable-info output rejected");
}

int main(void)
{
    test_register_addresses();
    test_sentinel_constants();
    test_codec_byte_order();
    test_named_commands();
    test_cmd_result_decode();
    test_cmd1_status();
    test_cd321x_transport_decode();
    test_cd321x_dp_pin_decode();
    test_apple_cable_info_codec();
    printf("apple-tps6598x: register/4CC + CD321x alt-mode codecs passed\n");
    return 0;
}
