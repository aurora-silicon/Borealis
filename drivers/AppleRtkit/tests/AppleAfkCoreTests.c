/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleAfkCore.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-afk: FAIL: %s\n", what);
        exit(1);
    }
}

/* Compile-time layout proof lives in apple_afk.h (_Static_assert on every
 * wire struct); these are the runtime companions, pinning the same numbers
 * the spec's SS5.4 worked vectors and afk.c cite. */
static void test_struct_sizes(void)
{
    check(sizeof(struct ntasi_afk_rb_hdr) == 0xC0, "afk_rb_hdr size 0xC0");
    check(offsetof(struct ntasi_afk_rb_hdr, rptr) == 0x40, "afk_rb_hdr.rptr @ 0x40 (afk.c:15)");
    check(offsetof(struct ntasi_afk_rb_hdr, wptr) == 0x80, "afk_rb_hdr.wptr @ 0x80 (afk.c:17)");
    check(NTASI_AFK_RB_HDR_DATA_OFF == 0xC0, "ring data starts @ 0xC0 (afk.c:158)");

    check(sizeof(struct ntasi_afk_qe) == 16, "afk_qe size 16 (afk.c:42-48)");
    check(sizeof(struct ntasi_epic_hdr) == 16, "epic_hdr size 16 (afk.c:50-56)");
    check(sizeof(struct ntasi_epic_sub_hdr) == 24, "epic_sub_hdr size 24 (afk.c:58-68)");
    check(sizeof(struct ntasi_epic_cmd) == 30, "epic_cmd size 30 (afk.c:75-83)");
    check(sizeof(struct ntasi_epic_cmd_msg) == 70, "command QE payload 16+24+30=70 (afk.c:499-503)");

    check(NTASI_AFK_QE_MAGIC == 0x20504F49u, "QE_MAGIC ' POI' = 0x20504F49 (afk.c:133)");
    check(NTASI_AFK_BLOCK_SIZE == 64, "BLOCK_SHIFT=6 -> 64-byte blocks (afk.c:132)");
}

/* ---- Doorbell messages (SS2.2, SS5.4 "AFK doorbells") ---- */

static void test_doorbell_type(void)
{
    check(NTASI_AFK_RBEP_TYPE_MASK == 0xFFFF000000000000ull, "RBEP_TYPE mask bits[63:48] (afk.c:135)");
    check(ntasi_afk_rbep_type(0x0089000001001234ull) == NTASI_AFK_RBEP_GETBUF,
          "type extraction: GETBUF");
    check(ntasi_afk_rbep_type(0x008A000301001234ull) == NTASI_AFK_RBEP_INIT_TX,
          "type extraction: INIT_TX");
    check(ntasi_afk_rbep_type(0) == 0, "type extraction: zero payload -> type 0");
}

static void test_doorbell_encode(void)
{
    check(ntasi_afk_msg_init() == 0x0080000000000000ull, "msg_init == RBEP_INIT<<48");
    check(ntasi_afk_msg_getbuf_ack(0xF80004000ull) == 0x00A1000F80004000ull,
          "msg_getbuf_ack DVA packing");
    check(ntasi_afk_msg_start() == 0x00A3000000000000ull, "msg_start == RBEP_START<<48 (afk.c:235)");
    check(ntasi_afk_msg_send(0x1240u) == 0x00A2000000001240ull, "msg_send wptr packing");
    check(ntasi_afk_msg_shutdown() == 0x00C0000000000000ull,
          "msg_shutdown == RBEP_SHUTDOWN<<48 (afk.c:666)");

    /* Every encoded doorbell round-trips through the type extractor. */
    check(ntasi_afk_rbep_type(ntasi_afk_msg_init()) == NTASI_AFK_RBEP_INIT, "init round-trip");
    check(ntasi_afk_rbep_type(ntasi_afk_msg_getbuf_ack(0)) == NTASI_AFK_RBEP_GETBUF_ACK,
          "getbuf_ack round-trip");
    check(ntasi_afk_rbep_type(ntasi_afk_msg_start()) == NTASI_AFK_RBEP_START, "start round-trip");
    check(ntasi_afk_rbep_type(ntasi_afk_msg_send(0)) == NTASI_AFK_RBEP_SEND, "send round-trip");
    check(ntasi_afk_rbep_type(ntasi_afk_msg_shutdown()) == NTASI_AFK_RBEP_SHUTDOWN,
          "shutdown round-trip");
}

static void test_getbuf_parse(void)
{
    uint32_t size = 0;
    uint16_t tag = 0;

    /* SS5.4: msg 0x0089000001001234 -> size 0x100<<6=0x4000, tag 0x1234. */
    check(ntasi_afk_getbuf_parse(0x0089000001001234ull, &size, &tag) == NTASI_AFK_OK,
          "getbuf_parse ok");
    check(size == 0x4000, "getbuf size 0x4000");
    check(tag == 0x1234, "getbuf tag 0x1234");

    /* Reject a message that isn't RBEP_GETBUF (e.g. an INIT_TX doorbell). */
    check(ntasi_afk_getbuf_parse(0x008A000301001234ull, &size, &tag) == NTASI_AFK_ERR_TYPE,
          "getbuf_parse rejects wrong type");
    check(ntasi_afk_getbuf_parse(0x0089000001001234ull, NULL, &tag) == NTASI_AFK_ERR_ARGUMENT,
          "getbuf_parse rejects NULL out");
}

static void test_initrb_parse(void)
{
    uint32_t base = 0, size = 0;
    uint16_t tag = 0;

    /* SS5.4: msg 0x008A000301001234 -> base 0x3<<6=0xC0, size 0x4000, tag 0x1234. */
    check(ntasi_afk_initrb_parse(0x008A000301001234ull, &base, &size, &tag) == NTASI_AFK_OK,
          "initrb_parse (TX) ok");
    check(base == 0xC0, "initrb base 0xC0");
    check(size == 0x4000, "initrb size 0x4000");
    check(tag == 0x1234, "initrb tag 0x1234");

    /* RBEP_INIT_RX (0x8b) uses the identical field layout (afk.c:127, 216-219). */
    uint64_t rx_msg = ((uint64_t)NTASI_AFK_RBEP_INIT_RX << 48) | 0x000301001234ull;
    check(ntasi_afk_initrb_parse(rx_msg, &base, &size, &tag) == NTASI_AFK_OK,
          "initrb_parse (RX) ok");
    check(base == 0xC0 && size == 0x4000 && tag == 0x1234, "initrb RX fields match TX layout");

    /* Reject anything that isn't INIT_TX/INIT_RX. */
    check(ntasi_afk_initrb_parse(0x0089000001001234ull, &base, &size, &tag) ==
              NTASI_AFK_ERR_TYPE,
          "initrb_parse rejects GETBUF");
}

static void test_rb_size_valid(void)
{
    /* afk_rb_init's sanity check (afk.c:153): hdr->bufsz + sizeof(hdr) == INITRB_SIZE. */
    check(ntasi_afk_rb_size_valid(0x4000 - 0xC0, 0x4000), "rb size valid for 0x4000 ring");
    check(!ntasi_afk_rb_size_valid(0x4000 - 0xC0 + 1, 0x4000), "rb size rejects off-by-one");
    check(!ntasi_afk_rb_size_valid(0x4000, 0x4000), "rb size rejects header-not-subtracted");
}

/* ---- afk_qe pack/parse (SS2.3, SS5.4) ---- */

static void test_qe_pack(void)
{
    uint8_t out[NTASI_AFK_QE_SIZE];
    size_t n = ntasi_afk_qe_pack(1, 3, 70, out);
    check(n == 16, "qe_pack returns 16");

    static const uint8_t expect[16] = {
        0x49, 0x4F, 0x50, 0x20, /* magic "IOP " little-endian (afk.c:133) */
        0x46, 0x00, 0x00, 0x00, /* size 70 = 0x46 */
        0x01, 0x00, 0x00, 0x00, /* channel 1 */
        0x03, 0x00, 0x00, 0x00, /* type TYPE_COMMAND = 3 */
    };
    for (size_t i = 0; i < 16; i++) {
        if (out[i] != expect[i]) {
            printf("apple-afk: FAIL: qe_pack byte %zu: got 0x%02x want 0x%02x\n", i, out[i],
                   expect[i]);
            exit(1);
        }
    }
}

static void test_qe_parse(void)
{
    uint8_t buf[NTASI_AFK_QE_SIZE];
    uint32_t size = 0, channel = 0, type = 0;

    ntasi_afk_qe_pack(7, NTASI_EPIC_TYPE_REPLY, 128, buf);
    check(ntasi_afk_qe_parse(buf, &size, &channel, &type) == NTASI_AFK_OK, "qe_parse ok");
    check(size == 128 && channel == 7 && type == NTASI_EPIC_TYPE_REPLY, "qe_parse round-trip");

    /* Corrupt the magic and confirm it's rejected, not silently accepted. */
    buf[0] ^= 0xff;
    check(ntasi_afk_qe_parse(buf, &size, &channel, &type) == NTASI_AFK_ERR_MAGIC,
          "qe_parse rejects bad magic");
}

/* ---- Ring index / wrap math (SS2.3, SS5.4 "Ring math") ---- */

static void test_tx_plan_basic(void)
{
    ntasi_afk_txslot_t slot;

    /* SS5.4: rptr=0, wptr=0, bufsz=0x4000, payload=70 -> hdr_off 0, data_off 16, new_wptr 128. */
    check(ntasi_afk_tx_plan(0, 0, 0x4000, 70, &slot) == NTASI_AFK_OK, "tx_plan basic ok");
    check(slot.hdr_off == 0, "tx_plan basic hdr_off");
    check(slot.data_off == 16, "tx_plan basic data_off");
    check(slot.new_wptr == 128, "tx_plan basic new_wptr = ALIGN_UP(16+70,64)");
    check(!slot.wrapped, "tx_plan basic not wrapped");
}

static void test_tx_plan_wrap(void)
{
    ntasi_afk_txslot_t slot;

    /* SS5.4: bufsz=0x4000, wptr=0x3FC0, payload=70: only 0x40 bytes remain above wptr, too
     * small for the 16-byte header + 70-byte payload -> header rewritten at offset 0, new_wptr
     * 128, wrapped=true (afk.c:323-327). rptr is chosen far enough ahead (0x1000) that the
     * wrapped write does not collide with unconsumed data (afk.c:306-314). */
    check(ntasi_afk_tx_plan(0x1000, 0x3FC0, 0x4000, 70, &slot) == NTASI_AFK_OK, "tx_plan wrap ok");
    check(slot.hdr_off == 0, "tx_plan wrap hdr_off rewritten to 0");
    check(slot.data_off == 16, "tx_plan wrap data_off");
    check(slot.new_wptr == 128, "tx_plan wrap new_wptr");
    check(slot.wrapped, "tx_plan wrap flag set");
}

static void test_tx_plan_full(void)
{
    ntasi_afk_txslot_t slot;

    /* rptr just ahead of where the wrapped write would land: buffer_full (afk.c:352-354). */
    check(ntasi_afk_tx_plan(64, 0x3FC0, 0x4000, 70, &slot) == NTASI_AFK_ERR_FULL,
          "tx_plan rejects when rptr blocks the wrap");

    /* wptr < rptr and the advance would reach or pass rptr. */
    check(ntasi_afk_tx_plan(200, 100, 0x4000, 1000, &slot) == NTASI_AFK_ERR_FULL,
          "tx_plan rejects wptr<rptr overrun");

    check(ntasi_afk_tx_plan(0, 0, 0x4000, 70, NULL) == NTASI_AFK_ERR_ARGUMENT,
          "tx_plan rejects NULL out");
}

static void test_rx_advance(void)
{
    /* SS5.4: rptr=0x3FC0, entry_size=16+48=64, bufsz=0x4000 -> ALIGN_UP(0x4000,64)=0x4000,
     * which equals bufsz, so it wraps to 0 (afk.c:369-373). */
    check(ntasi_afk_rx_advance(0x3FC0, 16 + 48, 0x4000) == 0, "rx_advance wraps at bufsz");

    /* Ordinary advance, no wrap: rptr 0 -> 16+54=70 -> ALIGN_UP(70,64)=128. */
    check(ntasi_afk_rx_advance(0, 16 + 54, 0x4000) == 128, "rx_advance ordinary alignment");
}

/* ---- EPIC command (SS2.4, SS5.4 "EPIC command") ---- */

static void test_epic_cmd_pack(void)
{
    uint8_t out[NTASI_EPIC_CMD_MSG_SIZE];
    size_t n = ntasi_epic_cmd_pack(5, 0xc0, 0x10018000ull, 0x11, 0x1001C000ull, 0x4000, out);
    check(n == 70, "epic_cmd_pack returns 70");

    check(out[0] == 0x02, "epic_hdr.version byte 0 = 0x02");
    check(out[1] == 0x05 && out[2] == 0x00, "epic_hdr.seq bytes 1-2 = 05 00");
    check(out[16 + 4] == 0x04, "epic_sub_hdr.version byte 20 = 0x04");
    check(out[21] == 0x30, "epic_sub_hdr.category byte 21 = CAT_COMMAND 0x30");
    check(out[22] == 0xC0 && out[23] == 0x00, "epic_sub_hdr.type bytes 22-23 = C0 00");

    /* offsets within the 70-byte blob: retcode@40, rxbuf@44, txbuf@52, rxlen@60, txlen@64. */
    check(out[40] == 0 && out[41] == 0 && out[42] == 0 && out[43] == 0, "cmd.retcode@40 = 0");
    static const uint8_t rxbuf_le[8] = {0x00, 0xC0, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t txbuf_le[8] = {0x00, 0x80, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00};
    for (int i = 0; i < 8; i++) {
        if (out[44 + i] != rxbuf_le[i]) {
            printf("apple-afk: FAIL: cmd.rxbuf byte %d\n", i);
            exit(1);
        }
        if (out[52 + i] != txbuf_le[i]) {
            printf("apple-afk: FAIL: cmd.txbuf byte %d\n", i);
            exit(1);
        }
    }
    check(out[60] == 0x00 && out[61] == 0x40 && out[62] == 0 && out[63] == 0,
          "cmd.rxlen@60 = 0x4000 LE");
    check(out[64] == 0x11 && out[65] == 0 && out[66] == 0 && out[67] == 0,
          "cmd.txlen@64 = 0x11 LE");
    check(out[68] == 0 && out[69] == 0, "cmd.rxcookie/txcookie = 0");
}

static void test_epic_cmd_roundtrip(void)
{
    uint8_t buf[NTASI_EPIC_CMD_MSG_SIZE];
    ntasi_epic_cmd_pack(42, 0x30, 0x2000ull, 4, 0x3000ull, 8, buf);

    uint16_t seq = 0, sub_type = 0;
    uint64_t tx_dva = 0, rx_dva = 0;
    uint32_t tx_len = 0, rx_len = 0;
    check(ntasi_epic_cmd_parse(buf, &seq, &sub_type, &tx_dva, &tx_len, &rx_dva, &rx_len) ==
              NTASI_AFK_OK,
          "epic_cmd_parse ok");
    check(seq == 42, "epic_cmd_parse seq");
    check(sub_type == 0x30, "epic_cmd_parse sub_type");
    check(tx_dva == 0x2000 && tx_len == 4, "epic_cmd_parse tx fields");
    check(rx_dva == 0x3000 && rx_len == 8, "epic_cmd_parse rx fields");

    /* Corrupt the category byte (offset 16+5=21): no longer CAT_COMMAND -> rejected. */
    buf[21] = NTASI_EPIC_CAT_NOTIFY;
    check(ntasi_epic_cmd_parse(buf, &seq, &sub_type, &tx_dva, &tx_len, &rx_dva, &rx_len) ==
              NTASI_AFK_ERR_TYPE,
          "epic_cmd_parse rejects wrong category");

    check(ntasi_epic_cmd_parse(NULL, &seq, &sub_type, &tx_dva, &tx_len, &rx_dva, &rx_len) ==
              NTASI_AFK_ERR_ARGUMENT,
          "epic_cmd_parse rejects NULL input");
}

int main(void)
{
    test_struct_sizes();
    test_doorbell_type();
    test_doorbell_encode();
    test_getbuf_parse();
    test_initrb_parse();
    test_rb_size_valid();
    test_qe_pack();
    test_qe_parse();
    test_tx_plan_basic();
    test_tx_plan_wrap();
    test_tx_plan_full();
    test_rx_advance();
    test_epic_cmd_pack();
    test_epic_cmd_roundtrip();
    printf("apple-afk: AFK/EPIC framing codec passed\n");
    return 0;
}
