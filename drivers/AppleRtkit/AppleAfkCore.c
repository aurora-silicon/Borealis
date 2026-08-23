/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleAfkCore.h"

/*
 * Little-endian byte marshaling helpers. The wire structs declared in
 * apple_afk.h exist so their sizeof()/offsetof() can be _Static_assert'd
 * against afk.c's PACKED layouts at compile time; the actual pack/parse
 * functions below write/read explicit LE bytes through those offsets
 * instead of memcpy-ing the structs, so the codec's output does not depend
 * on the host's endianness or struct-layout ABI.
 */

static void put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static uint16_t get_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u64le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
}

static uint64_t get_u64le(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static uint64_t field_prep(uint64_t mask, unsigned shift, uint64_t value)
{
    return (value << shift) & mask;
}

static uint64_t field_get(uint64_t mask, unsigned shift, uint64_t msg)
{
    return (msg & mask) >> shift;
}

static uint32_t align_up_u32(uint32_t x, uint32_t a)
{
    return (x + (a - 1)) & ~(a - 1);
}

/* ---- Doorbell messages ---- */

uint8_t ntasi_afk_rbep_type(uint64_t msg)
{
    return (uint8_t)field_get(NTASI_AFK_RBEP_TYPE_MASK, NTASI_AFK_RBEP_TYPE_SHIFT, msg);
}

uint64_t ntasi_afk_msg_init(void)
{
    return field_prep(NTASI_AFK_RBEP_TYPE_MASK, NTASI_AFK_RBEP_TYPE_SHIFT, NTASI_AFK_RBEP_INIT);
}

uint64_t ntasi_afk_msg_start(void)
{
    return field_prep(NTASI_AFK_RBEP_TYPE_MASK, NTASI_AFK_RBEP_TYPE_SHIFT, NTASI_AFK_RBEP_START);
}

uint64_t ntasi_afk_msg_shutdown(void)
{
    return field_prep(NTASI_AFK_RBEP_TYPE_MASK, NTASI_AFK_RBEP_TYPE_SHIFT, NTASI_AFK_RBEP_SHUTDOWN);
}

uint64_t ntasi_afk_msg_getbuf_ack(uint64_t dva)
{
    return field_prep(NTASI_AFK_RBEP_TYPE_MASK, NTASI_AFK_RBEP_TYPE_SHIFT,
                       NTASI_AFK_RBEP_GETBUF_ACK) |
           field_prep(NTASI_AFK_GETBUF_ACK_DVA_MASK, 0, dva);
}

uint64_t ntasi_afk_msg_send(uint32_t wptr)
{
    return field_prep(NTASI_AFK_RBEP_TYPE_MASK, NTASI_AFK_RBEP_TYPE_SHIFT, NTASI_AFK_RBEP_SEND) |
           field_prep(NTASI_AFK_SEND_WPTR_MASK, 0, wptr);
}

int ntasi_afk_getbuf_parse(uint64_t msg, uint32_t *size_bytes, uint16_t *tag)
{
    if (size_bytes == NULL || tag == NULL)
        return NTASI_AFK_ERR_ARGUMENT;
    if (ntasi_afk_rbep_type(msg) != NTASI_AFK_RBEP_GETBUF)
        return NTASI_AFK_ERR_TYPE;

    uint32_t size_field =
        (uint32_t)field_get(NTASI_AFK_GETBUF_SIZE_MASK, NTASI_AFK_GETBUF_SIZE_SHIFT, msg);
    *size_bytes = size_field << NTASI_AFK_BLOCK_SHIFT;
    *tag = (uint16_t)field_get(NTASI_AFK_GETBUF_TAG_MASK, 0, msg);
    return NTASI_AFK_OK;
}

int ntasi_afk_initrb_parse(uint64_t msg, uint32_t *base_bytes, uint32_t *size_bytes, uint16_t *tag)
{
    if (base_bytes == NULL || size_bytes == NULL || tag == NULL)
        return NTASI_AFK_ERR_ARGUMENT;

    uint8_t type = ntasi_afk_rbep_type(msg);
    if (type != NTASI_AFK_RBEP_INIT_TX && type != NTASI_AFK_RBEP_INIT_RX)
        return NTASI_AFK_ERR_TYPE;

    uint32_t base_field =
        (uint32_t)field_get(NTASI_AFK_INITRB_OFFSET_MASK, NTASI_AFK_INITRB_OFFSET_SHIFT, msg);
    uint32_t size_field =
        (uint32_t)field_get(NTASI_AFK_INITRB_SIZE_MASK, NTASI_AFK_INITRB_SIZE_SHIFT, msg);
    *base_bytes = base_field << NTASI_AFK_BLOCK_SHIFT;
    *size_bytes = size_field << NTASI_AFK_BLOCK_SHIFT;
    *tag = (uint16_t)field_get(NTASI_AFK_INITRB_TAG_MASK, 0, msg);
    return NTASI_AFK_OK;
}

bool ntasi_afk_rb_size_valid(uint32_t hdr_bufsz, uint32_t initrb_size_bytes)
{
    return (uint64_t)hdr_bufsz + NTASI_AFK_RB_HDR_DATA_OFF == (uint64_t)initrb_size_bytes;
}

/* ---- Queue entry (afk_qe) pack/parse ---- */

size_t ntasi_afk_qe_pack(uint32_t channel, uint32_t type, uint32_t size,
                          uint8_t out[NTASI_AFK_QE_SIZE])
{
    if (out != NULL) {
        put_u32le(out + offsetof(struct ntasi_afk_qe, magic), NTASI_AFK_QE_MAGIC);
        put_u32le(out + offsetof(struct ntasi_afk_qe, size), size);
        put_u32le(out + offsetof(struct ntasi_afk_qe, channel), channel);
        put_u32le(out + offsetof(struct ntasi_afk_qe, type), type);
    }
    return NTASI_AFK_QE_SIZE;
}

int ntasi_afk_qe_parse(const uint8_t in[NTASI_AFK_QE_SIZE], uint32_t *size, uint32_t *channel,
                        uint32_t *type)
{
    if (in == NULL || size == NULL || channel == NULL || type == NULL)
        return NTASI_AFK_ERR_ARGUMENT;

    uint32_t magic = get_u32le(in + offsetof(struct ntasi_afk_qe, magic));
    if (magic != NTASI_AFK_QE_MAGIC)
        return NTASI_AFK_ERR_MAGIC;

    *size = get_u32le(in + offsetof(struct ntasi_afk_qe, size));
    *channel = get_u32le(in + offsetof(struct ntasi_afk_qe, channel));
    *type = get_u32le(in + offsetof(struct ntasi_afk_qe, type));
    return NTASI_AFK_OK;
}

/* ---- Ring index / wrap math ---- */

int ntasi_afk_tx_plan(uint32_t rptr, uint32_t wptr, uint32_t bufsz, uint32_t payload_len,
                       ntasi_afk_txslot_t *out)
{
    if (out == NULL || bufsz <= NTASI_AFK_QE_SIZE)
        return NTASI_AFK_ERR_ARGUMENT;
    if (rptr >= bufsz || wptr >= bufsz || payload_len > bufsz)
        return NTASI_AFK_ERR_RANGE;

    /* advance = ALIGN_UP(sizeof(afk_qe) + size, 1 << BLOCK_SHIFT) (afk.c:304). */
    uint32_t buf_advance = align_up_u32(NTASI_AFK_QE_SIZE + payload_len, NTASI_AFK_BLOCK_SIZE);

    /* Fullness checks, mirrored verbatim from afk_epic_tx (afk.c:306-314). */
    if (wptr < rptr && buf_advance >= (rptr - wptr))
        return NTASI_AFK_ERR_FULL;
    if (wptr >= rptr) {
        bool fits_above_wptr =
            (buf_advance < bufsz - wptr) || (buf_advance == bufsz - wptr && rptr != 0);
        if (!fits_above_wptr && buf_advance >= rptr)
            return NTASI_AFK_ERR_FULL;
    }

    uint32_t hdr_off = wptr;
    uint32_t cursor = wptr + NTASI_AFK_QE_SIZE; /* afk.c:321 `wptr += sizeof(struct afk_qe)` */
    if (cursor > bufsz)
        return NTASI_AFK_ERR_RANGE; /* would need a header that doesn't fit at all */

    bool wrapped = false;
    /* afk.c:323-327: entry does not fit above wptr -> rewrite header at 0. */
    if (payload_len > bufsz - cursor) {
        hdr_off = 0;
        cursor = NTASI_AFK_QE_SIZE;
        wrapped = true;
    }

    uint32_t data_off = cursor;
    cursor += payload_len;                          /* afk.c:329 `wptr += size` */
    cursor = align_up_u32(cursor, NTASI_AFK_BLOCK_SIZE); /* afk.c:330 */
    if (cursor >= bufsz)                             /* afk.c:331-332 */
        cursor = 0;

    out->hdr_off = hdr_off;
    out->data_off = data_off;
    out->new_wptr = cursor;
    out->wrapped = wrapped;
    return NTASI_AFK_OK;
}

uint32_t ntasi_afk_rx_advance(uint32_t rptr, uint32_t entry_size, uint32_t bufsz)
{
    /* afk.c:369-373: rptr = ALIGN_UP(rptr + sizeof(*hdr) + hdr->size, 64); wrap at bufsz. */
    uint32_t r = align_up_u32(rptr + entry_size, NTASI_AFK_BLOCK_SIZE);
    if (r >= bufsz)
        r = 0;
    return r;
}

/* ---- EPIC command (70-byte QE payload) ---- */

size_t ntasi_epic_cmd_pack(uint16_t seq, uint16_t sub_type, uint64_t tx_dva, uint32_t tx_len,
                            uint64_t rx_dva, uint32_t rx_len,
                            uint8_t out[NTASI_EPIC_CMD_MSG_SIZE])
{
    if (out == NULL)
        return NTASI_EPIC_CMD_MSG_SIZE;

    size_t hdr_base = offsetof(struct ntasi_epic_cmd_msg, hdr);
    size_t sub_base = offsetof(struct ntasi_epic_cmd_msg, sub);
    size_t cmd_base = offsetof(struct ntasi_epic_cmd_msg, cmd);

    /* epic_hdr fields set by afk_epic_command (afk.c:510-511). */
    out[hdr_base + offsetof(struct ntasi_epic_hdr, version)] = 2;
    put_u16le(out + hdr_base + offsetof(struct ntasi_epic_hdr, seq), seq);
    out[hdr_base + offsetof(struct ntasi_epic_hdr, _pad)] = 0;
    put_u32le(out + hdr_base + offsetof(struct ntasi_epic_hdr, unk), 0);
    put_u64le(out + hdr_base + offsetof(struct ntasi_epic_hdr, timestamp), 0);

    /* epic_sub_hdr fields set by afk_epic_command (afk.c:512-516). */
    put_u32le(out + sub_base + offsetof(struct ntasi_epic_sub_hdr, length), NTASI_EPIC_CMD_SIZE);
    out[sub_base + offsetof(struct ntasi_epic_sub_hdr, version)] = 4;
    out[sub_base + offsetof(struct ntasi_epic_sub_hdr, category)] = NTASI_EPIC_CAT_COMMAND;
    put_u16le(out + sub_base + offsetof(struct ntasi_epic_sub_hdr, type), sub_type);
    put_u64le(out + sub_base + offsetof(struct ntasi_epic_sub_hdr, timestamp), 0);
    put_u16le(out + sub_base + offsetof(struct ntasi_epic_sub_hdr, seq), 0);
    out[sub_base + offsetof(struct ntasi_epic_sub_hdr, unk)] = 0;
    out[sub_base + offsetof(struct ntasi_epic_sub_hdr, flags)] = 0;
    put_u32le(out + sub_base + offsetof(struct ntasi_epic_sub_hdr, inline_len), 0);

    /* epic_cmd fields set by afk_epic_command (afk.c:517-520). */
    put_u32le(out + cmd_base + offsetof(struct ntasi_epic_cmd, retcode), 0);
    put_u64le(out + cmd_base + offsetof(struct ntasi_epic_cmd, rxbuf), rx_dva);
    put_u64le(out + cmd_base + offsetof(struct ntasi_epic_cmd, txbuf), tx_dva);
    put_u32le(out + cmd_base + offsetof(struct ntasi_epic_cmd, rxlen), rx_len);
    put_u32le(out + cmd_base + offsetof(struct ntasi_epic_cmd, txlen), tx_len);
    out[cmd_base + offsetof(struct ntasi_epic_cmd, rxcookie)] = 0;
    out[cmd_base + offsetof(struct ntasi_epic_cmd, txcookie)] = 0;

    return NTASI_EPIC_CMD_MSG_SIZE;
}

int ntasi_epic_cmd_parse(const uint8_t in[NTASI_EPIC_CMD_MSG_SIZE], uint16_t *seq,
                          uint16_t *sub_type, uint64_t *tx_dva, uint32_t *tx_len, uint64_t *rx_dva,
                          uint32_t *rx_len)
{
    if (in == NULL || seq == NULL || sub_type == NULL || tx_dva == NULL || tx_len == NULL ||
        rx_dva == NULL || rx_len == NULL)
        return NTASI_AFK_ERR_ARGUMENT;

    size_t hdr_base = offsetof(struct ntasi_epic_cmd_msg, hdr);
    size_t sub_base = offsetof(struct ntasi_epic_cmd_msg, sub);
    size_t cmd_base = offsetof(struct ntasi_epic_cmd_msg, cmd);

    uint8_t hdr_version = in[hdr_base + offsetof(struct ntasi_epic_hdr, version)];
    uint8_t sub_version = in[sub_base + offsetof(struct ntasi_epic_sub_hdr, version)];
    uint8_t category = in[sub_base + offsetof(struct ntasi_epic_sub_hdr, category)];

    /* Reject anything that isn't the exact command shape afk_epic_command
     * builds (afk.c:510-514): version 2/4 and CAT_COMMAND. */
    if (hdr_version != 2 || sub_version != 4 || category != NTASI_EPIC_CAT_COMMAND)
        return NTASI_AFK_ERR_TYPE;

    *seq = get_u16le(in + hdr_base + offsetof(struct ntasi_epic_hdr, seq));
    *sub_type = get_u16le(in + sub_base + offsetof(struct ntasi_epic_sub_hdr, type));
    *rx_dva = get_u64le(in + cmd_base + offsetof(struct ntasi_epic_cmd, rxbuf));
    *tx_dva = get_u64le(in + cmd_base + offsetof(struct ntasi_epic_cmd, txbuf));
    *rx_len = get_u32le(in + cmd_base + offsetof(struct ntasi_epic_cmd, rxlen));
    *tx_len = get_u32le(in + cmd_base + offsetof(struct ntasi_epic_cmd, txlen));

    return NTASI_AFK_OK;
}

int ntasi_epic_cmd_reply_parse(
    const uint8_t *in, size_t in_size, uint16_t expected_sub_type,
    int32_t *retcode, uint64_t *rx_dva, uint32_t *rx_len)
{
    size_t sub_base = offsetof(struct ntasi_epic_cmd_msg, sub);
    size_t cmd_base = offsetof(struct ntasi_epic_cmd_msg, cmd);
    uint16_t sub_type;

    if (in == NULL || retcode == NULL || rx_dva == NULL || rx_len == NULL)
        return NTASI_AFK_ERR_ARGUMENT;
    if (in_size < NTASI_EPIC_CMD_MSG_SIZE)
        return NTASI_AFK_ERR_RANGE;
    sub_type = get_u16le(in + sub_base +
                         offsetof(struct ntasi_epic_sub_hdr, type));
    if (in[offsetof(struct ntasi_epic_hdr, version)] != 2 ||
        in[sub_base + offsetof(struct ntasi_epic_sub_hdr, version)] != 4 ||
        in[sub_base + offsetof(struct ntasi_epic_sub_hdr, category)] !=
            NTASI_EPIC_CAT_REPLY ||
        get_u32le(in + sub_base +
                  offsetof(struct ntasi_epic_sub_hdr, length)) !=
            NTASI_EPIC_CMD_SIZE ||
        sub_type != expected_sub_type)
        return NTASI_AFK_ERR_TYPE;
    *retcode = (int32_t)get_u32le(
        in + cmd_base + offsetof(struct ntasi_epic_cmd, retcode));
    *rx_dva = get_u64le(in + cmd_base +
                        offsetof(struct ntasi_epic_cmd, rxbuf));
    *rx_len = get_u32le(in + cmd_base +
                        offsetof(struct ntasi_epic_cmd, rxlen));
    return NTASI_AFK_OK;
}
