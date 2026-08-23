/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleSmcCore.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-smc: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_resource_private_companion(void)
{
    check(ntasi_smc_resource_private_companion_matches(
              NTASI_SMC_CM_RESOURCE_TYPE_MEMORY, 0xA2400000u, 0x00000002u,
              UINT64_C(0x00000002A2400000)),
          "ASC QWordMemory companion matches");
    check(ntasi_smc_resource_private_companion_matches(
              NTASI_SMC_CM_RESOURCE_TYPE_MEMORY, 0xA3E00000u, 0x00000002u,
              UINT64_C(0x00000002A3E00000)),
          "SRAM QWordMemory companion matches");
    check(!ntasi_smc_resource_private_companion_matches(
              0u, 0xA2400000u, 0x00000002u,
              UINT64_C(0x00000002A2400000)),
          "wrong companion resource type is refused");
    check(!ntasi_smc_resource_private_companion_matches(
              NTASI_SMC_CM_RESOURCE_TYPE_MEMORY, 0xA2400001u, 0x00000002u,
              UINT64_C(0x00000002A2400000)),
          "wrong companion low address is refused");
    check(!ntasi_smc_resource_private_companion_matches(
              NTASI_SMC_CM_RESOURCE_TYPE_MEMORY, 0xA2400000u, 0x00000003u,
              UINT64_C(0x00000002A2400000)),
          "wrong companion high address is refused");
}

/* Pin every mask literally, the same way m1n1's GENMASK(msb,lsb) would
 * expand for the field layout given in smc.c lines 18-27. */
static void test_field_masks(void)
{
    check(NTASI_SMC_MSG_TYPE_MASK == 0x00000000000000FFull, "MSG_TYPE mask = GENMASK(7,0)");
    check(NTASI_SMC_MSG_ID_MASK == 0x000000000000F000ull, "MSG_ID mask = GENMASK(15,12)");
    check(NTASI_SMC_WRITE_KEY_SIZE_MASK == 0x0000000000FF0000ull,
          "WRITE_KEY_SIZE mask = GENMASK(23,16)");
    check(NTASI_SMC_WRITE_KEY_KEY_MASK == 0xFFFFFFFF00000000ull,
          "WRITE_KEY_KEY mask = GENMASK(63,32)");

    check(NTASI_SMC_RESULT_RESULT_MASK == 0x00000000000000FFull, "RESULT_RESULT mask = GENMASK(7,0)");
    check(NTASI_SMC_RESULT_ID_MASK == 0x000000000000F000ull, "RESULT_ID mask = GENMASK(15,12)");
    check(NTASI_SMC_RESULT_SIZE_MASK == 0x00000000FFFF0000ull, "RESULT_SIZE mask = GENMASK(31,16)");
    check(NTASI_SMC_RESULT_VALUE_MASK == 0xFFFFFFFF00000000ull, "RESULT_VALUE mask = GENMASK(63,32)");

    /* Shifts are just the lowest set bit of each mask -- pin those too. */
    check(NTASI_SMC_MSG_TYPE_SHIFT == 0u, "MSG_TYPE shift");
    check(NTASI_SMC_MSG_ID_SHIFT == 12u, "MSG_ID shift");
    check(NTASI_SMC_WRITE_KEY_SIZE_SHIFT == 16u, "WRITE_KEY_SIZE shift");
    check(NTASI_SMC_WRITE_KEY_KEY_SHIFT == 32u, "WRITE_KEY_KEY shift");
    check(NTASI_SMC_RESULT_RESULT_SHIFT == 0u, "RESULT_RESULT shift");
    check(NTASI_SMC_RESULT_ID_SHIFT == 12u, "RESULT_ID shift");
    check(NTASI_SMC_RESULT_SIZE_SHIFT == 16u, "RESULT_SIZE shift");
    check(NTASI_SMC_RESULT_VALUE_SHIFT == 32u, "RESULT_VALUE shift");
}

/* Pin the message-type constants, smc.c lines 10-16, verbatim. */
static void test_message_type_constants(void)
{
    check(NTASI_SMC_READ_KEY == 0x10u, "SMC_READ_KEY");
    check(NTASI_SMC_WRITE_KEY == 0x11u, "SMC_WRITE_KEY");
    check(NTASI_SMC_GET_KEY_BY_INDEX == 0x12u, "SMC_GET_KEY_BY_INDEX");
    check(NTASI_SMC_GET_KEY_INFO == 0x13u, "SMC_GET_KEY_INFO");
    check(NTASI_SMC_INITIALIZE == 0x17u, "SMC_INITIALIZE");
    check(NTASI_SMC_NOTIFICATION == 0x18u, "SMC_NOTIFICATION");
    check(NTASI_SMC_RW_KEY == 0x20u, "SMC_RW_KEY");

    check(NTASI_SMC_NUM_IDS == 16u, "SMC_NUM_IDS");
    check(NTASI_SMC_ENDPOINT == 0x20u, "SMC_ENDPOINT");
}

/* id = smc->msgid++ & 0xF (smc_cmd, smc.c line 95): free-running counter,
 * masked to 4 bits, wraps 0..15,0..15,... */
static void test_id_sequencing(void)
{
    uint32_t msgid = 0;

    for (unsigned i = 0; i < NTASI_SMC_NUM_IDS; i++) {
        uint8_t id = ntasi_smc_next_id(&msgid);
        check(id == (uint8_t)i, "id sequence 0..15");
    }
    check(msgid == NTASI_SMC_NUM_IDS, "msgid counter advanced 16 times");

    /* 17th call wraps back to 0, exactly like `smc->msgid++ & 0xF`. */
    check(ntasi_smc_next_id(&msgid) == 0, "id wraps at 16");
    check(ntasi_smc_next_id(&msgid) == 1, "id continues 1 after wrap");

    /* smc_init() draws its first id from the same free-running counter
     * without pre-masking (smc.c line 152); starting from msgid=0 the
     * effective id is 0 either way. */
    uint32_t init_msgid = 0;
    check(ntasi_smc_next_id(&init_msgid) == 0, "first id after smc_init() is 0");
}

/* smc_init(): FIELD_PREP(SMC_MSG_TYPE, SMC_INITIALIZE) |
 *             FIELD_PREP(SMC_MSG_ID, smc->msgid++);  (smc.c lines 151-152) */
static void test_build_initialize(void)
{
    /* First message the driver ever sends, id 0: just the type byte. */
    check(ntasi_smc_build_initialize(0) == 0x0000000000000017ull, "initialize id=0 literal");
    check(ntasi_smc_msg_type(ntasi_smc_build_initialize(0)) == NTASI_SMC_INITIALIZE,
          "initialize type round-trip");
    check(ntasi_smc_msg_id(ntasi_smc_build_initialize(0)) == 0, "initialize id=0 round-trip");

    uint64_t msg5 = ntasi_smc_build_initialize(5);
    check(msg5 == 0x0000000000005017ull, "initialize id=5 literal");
    check(ntasi_smc_msg_type(msg5) == NTASI_SMC_INITIALIZE, "initialize id=5 type round-trip");
    check(ntasi_smc_msg_id(msg5) == 5, "initialize id=5 id round-trip");
}

/*
 * smc_write_u32(): FIELD_PREP(SMC_MSG_TYPE, SMC_WRITE_KEY) |
 *                  FIELD_PREP(SMC_WRITE_KEY_SIZE, sizeof(value)) |
 *                  FIELD_PREP(SMC_WRITE_KEY_KEY, key);  (smc.c lines 176-178)
 * then smc_cmd() ORs in the id (smc.c line 99). Full command-message
 * construction round-trip.
 */
static void test_build_write_key(void)
{
    uint32_t key = ntasi_smc_key_encode("NTAP"); /* 0x4E544150 */
    check(key == 0x4E544150u, "NTAP encodes to 0x4E544150");

    uint64_t base = ntasi_smc_build_write_key(key, 4);
    check(base == 0x4E54415000040011ull, "write_key(NTAP,4) base literal");
    check(ntasi_smc_msg_type(base) == NTASI_SMC_WRITE_KEY, "write_key type round-trip");
    check(ntasi_smc_write_key_size(base) == 4, "write_key size round-trip");
    check(ntasi_smc_write_key_key(base) == key, "write_key key round-trip");
    check(ntasi_smc_msg_id(base) == 0, "write_key base id field starts clear");

    /* smc_cmd() adds the id after the fact -- chain set_id like smc.c does. */
    uint64_t full = ntasi_smc_msg_set_id(base, 3);
    check(full == 0x4E54415000043011ull, "write_key(NTAP,4) id=3 full literal");
    check(ntasi_smc_msg_type(full) == NTASI_SMC_WRITE_KEY, "full msg type unchanged by set_id");
    check(ntasi_smc_msg_id(full) == 3, "full msg id round-trip");
    check(ntasi_smc_write_key_size(full) == 4, "full msg size preserved by set_id");
    check(ntasi_smc_write_key_key(full) == key, "full msg key preserved by set_id");

    /* dcp.c's real call site: smc_write_u32(smc, dp2hdmi_pwr_gpio, 0x800001)
     * writes a 4-byte value through a non-4CC numeric key. Field packing
     * doesn't care whether the key came from a 4CC or a raw GPIO id. */
    uint64_t gpio_msg = ntasi_smc_build_write_key(0x12345678u, sizeof(uint32_t));
    check(ntasi_smc_write_key_key(gpio_msg) == 0x12345678u, "raw gpio key round-trip");
    check(ntasi_smc_write_key_size(gpio_msg) == sizeof(uint32_t), "raw gpio size round-trip");
}

/*
 * Read-side builders, pinned against proxyclient/m1n1/fw/smc.py
 * (SMCReadKey / SMCGetKeyByIndex / SMCGetKeyInfo) and Linux macsmc.c
 * (:146-148, :202, :214 at linux-asahi 030248d39b40).
 */
static void test_build_read_side(void)
{
    uint32_t key = ntasi_smc_key_encode("#KEY");

    uint64_t read4 = ntasi_smc_build_read_key(key, 4);
    check(read4 == 0x234B455900040010ull, "read_key(#KEY,4) literal");
    check(ntasi_smc_msg_type(read4) == NTASI_SMC_READ_KEY, "read_key type");
    check(ntasi_smc_write_key_size(read4) == 4, "read_key size field");
    check(ntasi_smc_write_key_key(read4) == key, "read_key key field");
    check(ntasi_smc_msg_id(read4) == 0, "read_key id starts clear");
    check(ntasi_smc_msg_set_id(read4, 9) == 0x234B455900049010ull,
          "read_key id=9 literal");

    uint64_t by_index = ntasi_smc_build_get_key_by_index(7);
    check(by_index == 0x0000000700000012ull, "get_key_by_index(7) literal");
    check(ntasi_smc_msg_type(by_index) == NTASI_SMC_GET_KEY_BY_INDEX,
          "get_key_by_index type");

    uint64_t info = ntasi_smc_build_get_key_info(key);
    check(info == 0x234B455900000013ull, "get_key_info(#KEY) literal");
    check(ntasi_smc_msg_type(info) == NTASI_SMC_GET_KEY_INFO,
          "get_key_info type");

    /* GET_KEY_BY_INDEX returns the key byte-swapped: fw/smc.py decodes
     * VALUE little-endian; macsmc.c:204 applies swab32(). */
    uint64_t result = ntasi_smc_build_result(0, 0, 0, 0x59454B23u);
    check(ntasi_smc_key_by_index_result_key(result) == key,
          "key_by_index result byte swap");

    /* GET_KEY_INFO shmem layout: size u8, big-endian 4CC type, flags u8
     * (fw/smc.py struct.unpack("B4sB"); macsmc.c:216-219). */
    static const uint8_t raw[6] = {4, 'u', 'i', '3', '2', 0xD5};
    struct ntasi_smc_key_info parsed;
    ntasi_smc_key_info_parse(raw, &parsed);
    check(parsed.size == 4, "key info size byte");
    check(parsed.type_code == ntasi_smc_key_encode("ui32"),
          "key info type code big-endian");
    check(parsed.flags == 0xD5, "key info flags byte");
}

/* smc_handle_msg() / smc_cmd() result parsing (smc.c lines 44-58, 105-106). */
static void test_result_fields(void)
{
    uint64_t result = ntasi_smc_build_result(0, 3, 4, 0xDEADBEEFu);
    check(result == 0xDEADBEEF00043000ull, "build_result literal");
    check(ntasi_smc_result_code(result) == 0, "result code round-trip");
    check(ntasi_smc_result_id(result) == 3, "result id round-trip");
    check(ntasi_smc_result_size(result) == 4, "result size round-trip");
    check(ntasi_smc_result_value(result) == 0xDEADBEEFu, "result value round-trip");
    check(!ntasi_smc_result_is_notification(result), "result is not a notification");

    /* smc_handle_msg: `if (result == SMC_NOTIFICATION) ...` (smc.c line 51). */
    uint64_t notif = ntasi_smc_build_result(NTASI_SMC_NOTIFICATION, 0, 0, 0x1234u);
    check(ntasi_smc_result_is_notification(notif), "notification result detected");
    check(ntasi_smc_result_value(notif) == 0x1234u, "notification value round-trip");

    /* smc_cmd(): `u32 ret = FIELD_GET(SMC_RESULT_RESULT, result); if (ret) ...`
     * -- a nonzero result code signals command failure. */
    uint64_t err = ntasi_smc_build_result(1, 7, 0, 0);
    check(ntasi_smc_result_code(err) != 0, "nonzero result code signals failure");
    check(ntasi_smc_result_id(err) == 7, "error result still carries its id");
}

/* 4CC key <-> u32, big-endian (key[0] = MSB), confirmed against m1n1's own
 * Python reference for the same bits[63:32] KEY field (see README.md). */
static void test_key_codec(void)
{
    check(ntasi_smc_key_encode("NTAP") == 0x4E544150u, "NTAP -> 0x4E544150");
    check(ntasi_smc_key_encode("#KEY") == 0x234B4559u, "#KEY -> 0x234B4559");
    check(ntasi_smc_key_encode("CLKH") == 0x434C4B48u, "CLKH -> 0x434C4B48");

    char out[4];
    ntasi_smc_key_decode(0x4E544150u, out);
    check(memcmp(out, "NTAP", 4) == 0, "0x4E544150 -> NTAP");
    ntasi_smc_key_decode(0x234B4559u, out);
    check(memcmp(out, "#KEY", 4) == 0, "0x234B4559 -> #KEY");

    /* Round-trip every byte position independently, including high-bit-set
     * bytes, to pin the byte order and rule out sign-extension bugs from
     * `char` being signed on the host platform. */
    static const unsigned char raw[4] = {0x80, 0x01, 0xFE, 0x7F};
    char raw_chars[4];
    for (int i = 0; i < 4; i++)
        raw_chars[i] = (char)raw[i];
    uint32_t encoded = ntasi_smc_key_encode(raw_chars);
    check(encoded == 0x8001FE7Fu, "high-bit-set byte round-trip encode");
    char decoded[4];
    ntasi_smc_key_decode(encoded, decoded);
    for (int i = 0; i < 4; i++)
        check((unsigned char)decoded[i] == raw[i], "high-bit-set byte round-trip decode");

    /* Full round-trip: string -> u32 -> string for a handful of real SMC
     * keys (Apple's public convention, e.g. via `smc.py`/`smccli.py`). */
    static const char *keys[] = {"NTAP", "#KEY", "CLKH", "REV ", "CHIS"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        uint32_t u = ntasi_smc_key_encode(keys[i]);
        char back[4];
        ntasi_smc_key_decode(u, back);
        check(memcmp(back, keys[i], 4) == 0, "key round-trip u32->string");
    }
}

int main(void)
{
    test_resource_private_companion();
    test_field_masks();
    test_message_type_constants();
    test_id_sequencing();
    test_build_initialize();
    test_build_write_key();
    test_build_read_side();
    test_result_fields();
    test_key_codec();
    printf("AppleSmcCore: message/key protocol codec passed\n");
    return 0;
}
