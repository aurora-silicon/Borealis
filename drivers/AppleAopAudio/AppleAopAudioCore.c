/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple AOP audio EPIC protocol marshalling.  See AppleAopAudioCore.h for
 * provenance, for why the internal microphone is not on the MCA complex, and
 * for the coefficient-count resolution.
 */

#include <string.h>

#include "AppleAopAudioCore.h"

/*
 * PDM filter coefficients as they appear in aop_audio.rs:50-81.
 *
 * VERIFIED byte-for-byte offline against this machine's own ADT: the first 400
 * bytes are exactly /arm-io/aop/iop-aop-nub/aop-audio/dc-2400000
 * `coefficients` from the pinned capture, and the remaining 80 bytes are zero
 * padding to fill the 120-slot wire array.  Reverse-engineered data reproduced
 * as a *fallback*; the shipping path prefers the platform's own copy.
 */
const uint8_t ntasi_aop_pdm_coefficients[NTASI_AOP_PDM_COEFF_BYTES] = {
    0x88, 0x03, 0x00, 0x00, 0x82, 0x08, 0x00, 0x00, 0x51, 0x12, 0x00, 0x00,
    0x0a, 0x23, 0x00, 0x00, 0xce, 0x3d, 0x00, 0x00, 0x97, 0x66, 0x00, 0x00,
    0x43, 0xa2, 0x00, 0x00, 0x9c, 0xf6, 0x00, 0x00, 0x53, 0x6a, 0x01, 0x00,
    0xe6, 0x04, 0x02, 0x00, 0x7e, 0xce, 0x02, 0x00, 0xae, 0xcf, 0x03, 0x00,
    0x2e, 0x11, 0x05, 0x00, 0x7d, 0x9b, 0x06, 0x00, 0x75, 0x76, 0x08, 0x00,
    0xd8, 0xa8, 0x0a, 0x00, 0xd2, 0x37, 0x0d, 0x00, 0x82, 0x26, 0x10, 0x00,
    0x86, 0x75, 0x13, 0x00, 0x97, 0x22, 0x17, 0x00, 0x39, 0x28, 0x1b, 0x00,
    0x89, 0x7d, 0x1f, 0x00, 0x2e, 0x16, 0x24, 0x00, 0x69, 0xe2, 0x28, 0x00,
    0x56, 0xcf, 0x2d, 0x00, 0x51, 0xc7, 0x32, 0x00, 0x80, 0xb2, 0x37, 0x00,
    0x87, 0x77, 0x3c, 0x00, 0x4c, 0xfc, 0x40, 0x00, 0xd9, 0x26, 0x45, 0x00,
    0x47, 0xde, 0x48, 0x00, 0xa0, 0x0b, 0x4c, 0x00, 0xc1, 0x9a, 0x4e, 0x00,
    0x1f, 0x7b, 0x50, 0x00, 0x68, 0xa0, 0x51, 0x00, 0x06, 0x03, 0x52, 0x00,
    0x4a, 0x25, 0x00, 0x00, 0x4c, 0xaf, 0x00, 0x00, 0xc0, 0x07, 0x02, 0x00,
    0x45, 0x99, 0x04, 0x00, 0x9a, 0x84, 0x08, 0x00, 0x7d, 0x38, 0x0d, 0x00,
    0x5f, 0x1a, 0x11, 0x00, 0xd9, 0x81, 0x11, 0x00, 0x80, 0x44, 0x0b, 0x00,
    0x8e, 0xe5, 0xfb, 0xff, 0xca, 0x32, 0xe3, 0xff, 0x52, 0xc7, 0xc4, 0xff,
    0xa6, 0xbc, 0xa8, 0xff, 0x83, 0xe6, 0x9a, 0xff, 0xb8, 0x5b, 0xa8, 0xff,
    0x6b, 0xae, 0xdb, 0xff, 0xe7, 0xd8, 0x38, 0x00, 0x24, 0x42, 0xba, 0x00,
    0x33, 0x20, 0x50, 0x01, 0x6e, 0xdc, 0xe2, 0x01, 0x42, 0x23, 0x58, 0x02,
    0x2c, 0x50, 0x99, 0x02, 0xcf, 0xfa, 0xff, 0xff, 0x53, 0x0a, 0xff, 0xff,
    0x66, 0x23, 0xfb, 0xff, 0xa0, 0x3e, 0xf4, 0xff, 0xe6, 0x68, 0xf0, 0xff,
    0xb8, 0x35, 0xf7, 0xff, 0x56, 0xec, 0x04, 0x00, 0x37, 0xa3, 0x09, 0x00,
    0x00, 0xd4, 0xfe, 0xff, 0x78, 0xa3, 0xf5, 0xff, 0x03, 0xbf, 0xfe, 0xff,
    0x84, 0xd5, 0x0b, 0x00, 0xbe, 0x0b, 0x04, 0x00, 0x52, 0x54, 0xf2, 0xff,
    0x6d, 0x3f, 0xf8, 0xff, 0xc5, 0x7f, 0x0f, 0x00, 0xe6, 0x9e, 0x0c, 0x00,
    0x79, 0x03, 0xef, 0xff, 0xd5, 0x33, 0xed, 0xff, 0xec, 0xd1, 0x11, 0x00,
    0x7d, 0x69, 0x1a, 0x00, 0xd6, 0x55, 0xee, 0xff, 0x88, 0x66, 0xdc, 0xff,
    0x57, 0x26, 0x10, 0x00, 0xc7, 0x8d, 0x2e, 0x00, 0x82, 0x2e, 0xf3, 0xff,
    0x63, 0x69, 0xc4, 0xff, 0xcd, 0x08, 0x07, 0x00, 0x35, 0x34, 0x4b, 0x00,
    0xaf, 0x21, 0x02, 0x00, 0x83, 0xb6, 0xa1, 0xff, 0xe2, 0xd5, 0xef, 0xff,
    0x94, 0x9b, 0x76, 0x00, 0xf3, 0xd7, 0x25, 0x00, 0xff, 0xfc, 0x67, 0xff,
    0xe3, 0xac, 0xb6, 0xff, 0x52, 0x1b, 0xcc, 0x00, 0x3c, 0x8a, 0x8b, 0x00,
    0x9f, 0x0c, 0xcd, 0xfe, 0x5c, 0x68, 0xcc, 0xfe, 0x4d, 0xc5, 0x98, 0x02,
    0x82, 0xcf, 0xfb, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* -- little-endian store helpers ---------------------------------------- */

static void put8(uint8_t *p, size_t off, uint8_t v)
{
    p[off] = v;
}

static void put16(uint8_t *p, size_t off, uint16_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64(uint8_t *p, size_t off, uint64_t v)
{
    put32(p, off, (uint32_t)(v & 0xffffffffu));
    put32(p, off + 4, (uint32_t)((v >> 32) & 0xffffffffu));
}

static uint16_t get16(const uint8_t *p, size_t off)
{
    return (uint16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1] << 8));
}

static uint32_t get32(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16) |
           ((uint32_t)p[off + 3] << 24);
}

static uint64_t get64(const uint8_t *p, size_t off)
{
    return (uint64_t)get32(p, off) | ((uint64_t)get32(p, off + 4) << 32);
}

/* -- FourCC ------------------------------------------------------------- */

uint32_t ntasi_aop_fourcc(const char code[4])
{
    return ((uint32_t)(uint8_t)code[0] << 24) | ((uint32_t)(uint8_t)code[1] << 16) |
           ((uint32_t)(uint8_t)code[2] << 8) | (uint32_t)(uint8_t)code[3];
}

void ntasi_aop_fourcc_decode(uint32_t value, char out[4])
{
    out[0] = (char)((value >> 24) & 0xffu);
    out[1] = (char)((value >> 16) & 0xffu);
    out[2] = (char)((value >> 8) & 0xffu);
    out[3] = (char)(value & 0xffu);
}

/* -- EPIC header -------------------------------------------------------- */

int ntasi_aop_epic_header_encode(const struct ntasi_aop_epic_header *hdr, uint8_t *out,
                                 size_t capacity)
{
    if (hdr == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_EPIC_HEADER_SIZE)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, NTASI_AOP_EPIC_HEADER_SIZE);
    put8(out, NTASI_AOP_EPIC_OFF_VERSION, hdr->version);
    put16(out, NTASI_AOP_EPIC_OFF_SEQ, hdr->seq);
    put64(out, NTASI_AOP_EPIC_OFF_TIMESTAMP, hdr->timestamp);
    put32(out, NTASI_AOP_EPIC_OFF_LENGTH, hdr->length);
    put8(out, NTASI_AOP_EPIC_OFF_SUB_VERSION, hdr->sub_version);
    put8(out, NTASI_AOP_EPIC_OFF_CATEGORY, hdr->category);
    put16(out, NTASI_AOP_EPIC_OFF_SUBTYPE, hdr->subtype);
    put16(out, NTASI_AOP_EPIC_OFF_TAG, hdr->tag);
    put32(out, NTASI_AOP_EPIC_OFF_INLINE_LEN, hdr->inline_len);

    return NTASI_AOP_OK;
}

int ntasi_aop_epic_header_decode(const uint8_t *in, size_t length,
                                 struct ntasi_aop_epic_header *out)
{
    if (in == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (length < NTASI_AOP_EPIC_HEADER_SIZE)
        return NTASI_AOP_ERR_MALFORMED;

    out->version = in[NTASI_AOP_EPIC_OFF_VERSION];
    out->seq = get16(in, NTASI_AOP_EPIC_OFF_SEQ);
    out->timestamp = get64(in, NTASI_AOP_EPIC_OFF_TIMESTAMP);
    out->length = get32(in, NTASI_AOP_EPIC_OFF_LENGTH);
    out->sub_version = in[NTASI_AOP_EPIC_OFF_SUB_VERSION];
    out->category = in[NTASI_AOP_EPIC_OFF_CATEGORY];
    out->subtype = get16(in, NTASI_AOP_EPIC_OFF_SUBTYPE);
    out->tag = get16(in, NTASI_AOP_EPIC_OFF_TAG);
    out->inline_len = get32(in, NTASI_AOP_EPIC_OFF_INLINE_LEN);

    return NTASI_AOP_OK;
}

int ntasi_aop_epic_build_notify(uint16_t seq, uint16_t subtype, uint16_t tag,
                                uint32_t payload_length, uint8_t *out, size_t capacity)
{
    struct ntasi_aop_epic_header hdr;

    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    /* Tags are 1-based; 0 is the "no in-flight call" sentinel the AOP uses. */
    if (tag == 0)
        return NTASI_AOP_ERR_ARGUMENT;

    memset(&hdr, 0, sizeof(hdr));
    hdr.version = NTASI_AOP_EPIC_VERSION;
    hdr.seq = seq;
    hdr.length = payload_length;
    hdr.sub_version = NTASI_AOP_EPIC_SUB_VERSION;
    hdr.category = NTASI_AOP_EPIC_CATEGORY_NOTIFY;
    hdr.subtype = subtype;
    hdr.tag = tag;

    return ntasi_aop_epic_header_encode(&hdr, out, capacity);
}

/* -- service announcement / reply --------------------------------------- */

int ntasi_aop_service_announce_parse(const uint8_t *in, size_t length,
                                     struct ntasi_aop_service_announce *out)
{
    size_t i;

    if (in == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (length < NTASI_AOP_SERVICE_ANNOUNCE_LEN)
        return NTASI_AOP_ERR_MALFORMED;

    memset(out, 0, sizeof(*out));
    for (i = 0; i < NTASI_AOP_SERVICE_NAME_LEN; i++) {
        char c = (char)in[i];

        if (c == '\0')
            break;
        out->name[i] = c;
    }
    out->name[i] = '\0';
    out->retcode = get32(in, NTASI_AOP_SERVICE_OFF_RETCODE);
    out->channel = get32(in, NTASI_AOP_SERVICE_OFF_CHANNEL);

    return NTASI_AOP_OK;
}

bool ntasi_aop_service_is_audio(const struct ntasi_aop_service_announce *svc)
{
    if (svc == NULL)
        return false;
    /* aop.rs:732-739 maps exactly b"aop-audio" to the audio subdevice. */
    return strcmp(svc->name, "aop-audio") == 0;
}

int ntasi_aop_reply_parse(const struct ntasi_aop_epic_header *hdr, const uint8_t *payload,
                          size_t payload_length, struct ntasi_aop_reply *out)
{
    if (hdr == NULL || payload == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (hdr->category != NTASI_AOP_EPIC_CATEGORY_REPLY)
        return NTASI_AOP_ERR_MISMATCH;
    if (hdr->subtype != NTASI_AOP_EPIC_SUBTYPE_RETCODE &&
        hdr->subtype != NTASI_AOP_EPIC_SUBTYPE_RETCODE_PAYLOAD &&
        hdr->subtype != NTASI_AOP_EPIC_SUBTYPE_STRING)
        return NTASI_AOP_ERR_MISMATCH;
    /* aop.rs:428-435 rejects a reply that cannot even hold the return code. */
    if (payload_length < sizeof(uint32_t))
        return NTASI_AOP_ERR_MALFORMED;
    if (hdr->tag == 0)
        return NTASI_AOP_ERR_MALFORMED;

    out->retcode = get32(payload, 0);
    out->data = payload + sizeof(uint32_t);
    out->data_length = payload_length - sizeof(uint32_t);
    return NTASI_AOP_OK;
}

/* -- wrapped calls ------------------------------------------------------ */

int ntasi_aop_build_attach_device(uint32_t dev_id, uint8_t *out, size_t capacity,
                                  size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_ATTACH_DEVICE_BUF_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, NTASI_AOP_ATTACH_DEVICE_BUF_LEN);
    put32(out, 0x04, 0xFFFFFFFFu);                            /* unk0 */
    put32(out, 0x08, NTASI_AOP_CALLTYPE_AUDIO_ATTACH_DEVICE); /* calltype */
    put64(out, 0x20, NTASI_AOP_ATTACH_DEVICE_WIRE_LEN);       /* len */
    put32(out, 0x28, dev_id);

    *out_length = NTASI_AOP_ATTACH_DEVICE_BUF_LEN;
    return NTASI_AOP_OK;
}

int ntasi_aop_build_set_prop(uint32_t dev_id, uint32_t modifier, const uint8_t *payload,
                             size_t payload_length, uint8_t *out, size_t capacity,
                             size_t *out_length)
{
    size_t total;

    if (out == NULL || out_length == NULL || payload == NULL || payload_length == 0)
        return NTASI_AOP_ERR_ARGUMENT;
    if (payload_length > 0xffffffffu - NTASI_AOP_SET_PROP_LEN_BIAS)
        return NTASI_AOP_ERR_ARGUMENT;

    total = NTASI_AOP_SET_PROP_PROLOGUE + payload_length;
    if (capacity < total)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, total);
    put32(out, 0x04, 0xFFFFFFFFu); /* unk0, aop_audio.rs:238 */
    put32(out, 0x08, NTASI_AOP_CALLTYPE_AUDIO_SET_PROP);
    /*
     * `len` is the byte count following the first u32:
     * (52 - 4) + payload == payload + 0x30 (aop_audio.rs:242).
     */
    put32(out, 0x20, (uint32_t)(payload_length + NTASI_AOP_SET_PROP_LEN_BIAS));
    put32(out, 0x28, dev_id);
    put32(out, 0x2c, modifier);
    put32(out, 0x30, (uint32_t)payload_length); /* len2 */
    memcpy(out + NTASI_AOP_SET_PROP_PROLOGUE, payload, payload_length);

    *out_length = total;
    return NTASI_AOP_OK;
}

int ntasi_aop_build_power_setting(uint32_t dev_id, uint32_t cookie, uint32_t target_pstate,
                                  uint32_t unk1, uint8_t *out, size_t capacity,
                                  size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_POWER_SETTING_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    /* Only the three documented power states are legal. */
    if (target_pstate != NTASI_AOP_POWER_STATE_OFF &&
        target_pstate != NTASI_AOP_POWER_STATE_IDLE &&
        target_pstate != NTASI_AOP_POWER_STATE_ON)
        return NTASI_AOP_ERR_ARGUMENT;

    memset(out, 0, NTASI_AOP_POWER_SETTING_LEN);
    put32(out, 0x00, dev_id);
    put32(out, 0x04, cookie);
    put32(out, 0x14, target_pstate);
    put32(out, 0x18, unk1);

    *out_length = NTASI_AOP_POWER_SETTING_LEN;
    return NTASI_AOP_OK;
}

int ntasi_aop_build_power_message(uint32_t cookie, uint32_t target_pstate, uint32_t unk1,
                                  uint8_t *out, size_t capacity, size_t *out_length)
{
    uint8_t setting[NTASI_AOP_POWER_SETTING_LEN];
    size_t setting_length = 0;
    int rc;

    rc = ntasi_aop_build_power_setting(NTASI_AOP_DEV_HPAI, cookie, target_pstate, unk1,
                                       setting, sizeof(setting), &setting_length);
    if (rc != NTASI_AOP_OK)
        return rc;

    return ntasi_aop_build_set_prop(NTASI_AOP_DEV_HPAI, NTASI_AOP_PROP_POWER_SETTING,
                                    setting, setting_length, out, capacity, out_length);
}

int ntasi_aop_build_lpai_channel_config(uint8_t *out, size_t capacity, size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    /* aop_audio.rs:362-368 / m1n1 "initChannelControl (<7, 7, 1, 7>)". */
    memset(out, 0, NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN);
    put32(out, 0x00, 7u);
    put32(out, 0x04, 7u);
    put32(out, 0x08, 1u);
    put32(out, 0x0c, 7u);

    *out_length = NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN;
    return NTASI_AOP_OK;
}

int ntasi_aop_build_lpai_message(uint8_t *out, size_t capacity, size_t *out_length)
{
    uint8_t cfg[NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN];
    size_t cfg_length = 0;
    int rc;

    rc = ntasi_aop_build_lpai_channel_config(cfg, sizeof(cfg), &cfg_length);
    if (rc != NTASI_AOP_OK)
        return rc;

    return ntasi_aop_build_set_prop(NTASI_AOP_DEV_LPAI, NTASI_AOP_PROP_LPAI_CHANNEL, cfg,
                                    cfg_length, out, capacity, out_length);
}

/* -- PDM parameters ----------------------------------------------------- */

uint32_t ntasi_aop_pdm_tap_count(uint32_t filter_lengths)
{
    uint32_t total = 0;
    unsigned int i;

    for (i = 0; i < 3u; i++) {
        uint32_t length = (filter_lengths >> (8u * i)) & 0xffu;

        /* Only the symmetric half of each stage's taps is transferred. */
        total += (length + 1u) / 2u;
    }
    return total;
}

void ntasi_aop_pdm_params_default(struct ntasi_aop_pdm_params *out)
{
    if (out == NULL)
        return;

    memset(out, 0, sizeof(*out));
    out->bytes_per_sample = NTASI_AOP_PDM_BYTES_PER_SAMPLE;
    out->clock_source = NTASI_AOP_PDM_CLOCK_SOURCE;
    out->pdm_frequency = NTASI_AOP_PDM_FREQUENCY;
    out->pdmc_frequency = NTASI_AOP_PDMC_FREQUENCY;
    out->slow_clock_speed = NTASI_AOP_PDM_SLOW_CLOCK_SPEED;
    out->fast_clock_speed = NTASI_AOP_PDM_FAST_CLOCK_SPEED;
    out->channel_polarity_select = NTASI_AOP_PDM_CHANNEL_POLARITY;
    out->channel_phase_select = NTASI_AOP_PDM_CHANNEL_PHASE;
    out->filter_lengths = NTASI_AOP_FILTER_LENGTHS;
    out->ratio1 = NTASI_AOP_DECIMATION_RATIO1;
    out->ratio2 = NTASI_AOP_DECIMATION_RATIO2;
    out->ratio3 = NTASI_AOP_DECIMATION_RATIO3;
    out->channel_count = (uint8_t)NTASI_AOP_MIC_CHANNELS;
    out->latency = NTASI_AOP_DECIMATOR_LATENCY;
    out->mic_turn_on_time_ms = (uint16_t)NTASI_AOP_PDM_MIC_TURN_ON_MS;
    out->mic_settle_time_ms = (uint16_t)NTASI_AOP_PDM_MIC_SETTLE_MS;
    out->coefficient_count = ntasi_aop_pdm_tap_count(NTASI_AOP_FILTER_LENGTHS);
    memcpy(out->coefficients, ntasi_aop_pdm_coefficients, NTASI_AOP_PDM_COEFF_BYTES);
}

int ntasi_aop_pdm_params_validate(const struct ntasi_aop_pdm_params *params)
{
    uint32_t expected;
    uint32_t i;

    if (params == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    if (params->bytes_per_sample != 1u && params->bytes_per_sample != 2u &&
        params->bytes_per_sample != 4u)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (params->pdm_frequency == 0 || params->pdmc_frequency == 0)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (params->slow_clock_speed == 0 || params->fast_clock_speed == 0)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (params->ratio1 == 0 || params->ratio2 == 0 || params->ratio3 == 0)
        return NTASI_AOP_ERR_UNSUPPORTED;
    /* This machine's array is three microphones; anything else is not J414s. */
    if (params->channel_count != (uint8_t)NTASI_AOP_MIC_CHANNELS)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (params->coefficient_count == 0 ||
        params->coefficient_count > NTASI_AOP_PDM_COEFF_SLOTS)
        return NTASI_AOP_ERR_CAPACITY;

    /*
     * The fail-closed check the coefficient-count question demanded.  A table
     * whose length does not match its own filterLengths would silently
     * misconfigure the decimator, which is exactly the class of bug that
     * produces "it enumerates but records noise".
     */
    expected = ntasi_aop_pdm_tap_count(params->filter_lengths);
    if (expected == 0)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (expected != params->coefficient_count)
        return NTASI_AOP_ERR_MISMATCH;

    /* The padding slots must really be padding. */
    for (i = params->coefficient_count * 4u; i < NTASI_AOP_PDM_COEFF_BYTES; i++) {
        if (params->coefficients[i] != 0)
            return NTASI_AOP_ERR_MALFORMED;
    }

    return NTASI_AOP_OK;
}

/* -- APDM platform blob -------------------------------------------------- */

int ntasi_aop_apdm_parse(const uint8_t *blob, size_t length,
                         struct ntasi_aop_pdm_params *out)
{
    uint32_t total;
    uint16_t header_length;
    size_t coeff_bytes;

    if (blob == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (length < NTASI_AOP_APDM_HEADER_LEN)
        return NTASI_AOP_ERR_MALFORMED;
    if (get32(blob, 0x00) != NTASI_AOP_APDM_MAGIC)
        return NTASI_AOP_ERR_MALFORMED;
    if (get16(blob, 0x04) != (uint16_t)NTASI_AOP_APDM_VERSION)
        return NTASI_AOP_ERR_UNSUPPORTED;

    header_length = get16(blob, 0x06);
    if (header_length != (uint16_t)NTASI_AOP_APDM_HEADER_LEN)
        return NTASI_AOP_ERR_MALFORMED;

    total = get32(blob, 0x08);
    if (total < NTASI_AOP_APDM_HEADER_LEN || (size_t)total > length)
        return NTASI_AOP_ERR_MALFORMED;
    if (total > NTASI_AOP_APDM_MAX_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    coeff_bytes = (size_t)total - NTASI_AOP_APDM_HEADER_LEN;
    if ((coeff_bytes % 4u) != 0)
        return NTASI_AOP_ERR_MALFORMED;

    memset(out, 0, sizeof(*out));
    out->bytes_per_sample = get32(blob, 0x10);
    out->clock_source = get32(blob, 0x14);
    out->pdm_frequency = get32(blob, 0x18);
    out->pdmc_frequency = get32(blob, 0x1c);
    out->slow_clock_speed = get32(blob, 0x20);
    out->fast_clock_speed = get32(blob, 0x24);
    out->channel_polarity_select = get32(blob, 0x28);
    out->channel_phase_select = get32(blob, 0x2c);
    out->filter_lengths = get32(blob, 0x30);
    out->ratio1 = blob[0x34];
    out->ratio2 = blob[0x35];
    out->ratio3 = blob[0x36];
    out->channel_count = blob[0x37];
    out->latency = get32(blob, 0x38);
    out->mic_turn_on_time_ms = get16(blob, 0x3c);
    out->mic_settle_time_ms = get16(blob, 0x3e);
    out->coefficient_count = (uint32_t)(coeff_bytes / 4u);
    memcpy(out->coefficients, blob + NTASI_AOP_APDM_HEADER_LEN, coeff_bytes);

    return ntasi_aop_pdm_params_validate(out);
}

int ntasi_aop_apdm_encode(const struct ntasi_aop_pdm_params *params, uint8_t *out,
                          size_t capacity, size_t *out_length)
{
    size_t coeff_bytes;
    size_t total;
    int rc;

    if (params == NULL || out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    rc = ntasi_aop_pdm_params_validate(params);
    if (rc != NTASI_AOP_OK)
        return rc;

    coeff_bytes = (size_t)params->coefficient_count * 4u;
    total = NTASI_AOP_APDM_HEADER_LEN + coeff_bytes;
    if (capacity < total)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, total);
    put32(out, 0x00, NTASI_AOP_APDM_MAGIC);
    put16(out, 0x04, (uint16_t)NTASI_AOP_APDM_VERSION);
    put16(out, 0x06, (uint16_t)NTASI_AOP_APDM_HEADER_LEN);
    put32(out, 0x08, (uint32_t)total);
    put32(out, 0x0c, 0u); /* flags */
    put32(out, 0x10, params->bytes_per_sample);
    put32(out, 0x14, params->clock_source);
    put32(out, 0x18, params->pdm_frequency);
    put32(out, 0x1c, params->pdmc_frequency);
    put32(out, 0x20, params->slow_clock_speed);
    put32(out, 0x24, params->fast_clock_speed);
    put32(out, 0x28, params->channel_polarity_select);
    put32(out, 0x2c, params->channel_phase_select);
    put32(out, 0x30, params->filter_lengths);
    put8(out, 0x34, params->ratio1);
    put8(out, 0x35, params->ratio2);
    put8(out, 0x36, params->ratio3);
    put8(out, 0x37, params->channel_count);
    put32(out, 0x38, params->latency);
    put16(out, 0x3c, params->mic_turn_on_time_ms);
    put16(out, 0x3e, params->mic_settle_time_ms);
    memcpy(out + NTASI_AOP_APDM_HEADER_LEN, params->coefficients, coeff_bytes);

    *out_length = total;
    return NTASI_AOP_OK;
}

/* -- configuration payloads --------------------------------------------- */

int ntasi_aop_build_pdm_config(const struct ntasi_aop_pdm_params *params, uint8_t *out,
                               size_t capacity, size_t *out_length)
{
    int rc;

    if (params == NULL || out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_PDM_CONFIG_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    rc = ntasi_aop_pdm_params_validate(params);
    if (rc != NTASI_AOP_OK)
        return rc;

    memset(out, 0, NTASI_AOP_PDM_CONFIG_LEN);
    put32(out, 0x00, params->bytes_per_sample);
    put32(out, 0x04, params->clock_source);
    put32(out, 0x08, params->pdm_frequency);
    put32(out, 0x0c, params->pdmc_frequency);
    put32(out, 0x10, params->slow_clock_speed);
    put32(out, 0x14, params->fast_clock_speed);
    put32(out, 0x18, params->channel_polarity_select);
    put32(out, 0x1c, params->channel_phase_select);
    put32(out, 0x20, NTASI_AOP_PDM_UNK1);
    put16(out, 0x24, 0); /* unk2; m1n1 notes traces show 0 despite `latency` */
    put8(out, 0x26, params->ratio1);
    put8(out, 0x27, params->ratio2);
    put8(out, 0x28, params->ratio3);
    /* 0x29 pad */
    put32(out, 0x2a, params->filter_lengths);
    /*
     * coeff_bulk is the number of 120 array slots being transferred, not the
     * tap count; both Asahi and m1n1 send the full 120.  See the header.
     */
    put32(out, 0x2e, NTASI_AOP_PDM_COEFF_SLOTS);
    memcpy(out + 0x32, params->coefficients, NTASI_AOP_PDM_COEFF_BYTES);
    put32(out, 0x32 + NTASI_AOP_PDM_COEFF_BYTES, 1u); /* unk3 */
    put32(out, 0x36 + NTASI_AOP_PDM_COEFF_BYTES, params->mic_turn_on_time_ms);
    /* 0x3a + coeffs .. +16: two zeroed u64 */
    put32(out, 0x4a + NTASI_AOP_PDM_COEFF_BYTES, 1u); /* unk4 */
    put32(out, 0x4e + NTASI_AOP_PDM_COEFF_BYTES, params->mic_settle_time_ms);
    /* the remaining 69 + 1 bytes stay zero */

    *out_length = NTASI_AOP_PDM_CONFIG_LEN;
    return NTASI_AOP_OK;
}

int ntasi_aop_build_decimator_config(const struct ntasi_aop_pdm_params *params,
                                     uint8_t *out, size_t capacity, size_t *out_length)
{
    int rc;

    if (params == NULL || out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_DECIMATOR_CONFIG_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    rc = ntasi_aop_pdm_params_validate(params);
    if (rc != NTASI_AOP_OK)
        return rc;

    memset(out, 0, NTASI_AOP_DECIMATOR_CONFIG_LEN);
    put32(out, 0x00, params->latency);
    put8(out, 0x04, params->ratio1);
    put8(out, 0x05, params->ratio2);
    put8(out, 0x06, params->ratio3);
    /* 0x07 pad */
    put32(out, 0x08, params->filter_lengths);
    put32(out, 0x0c, NTASI_AOP_PDM_COEFF_SLOTS);
    memcpy(out + 0x10, params->coefficients, NTASI_AOP_PDM_COEFF_BYTES);

    *out_length = NTASI_AOP_DECIMATOR_CONFIG_LEN;
    return NTASI_AOP_OK;
}

int ntasi_aop_build_pdm_message(const struct ntasi_aop_pdm_params *params, uint8_t *out,
                                size_t capacity, size_t *out_length)
{
    uint8_t payload[NTASI_AOP_PDM_CONFIG_LEN];
    size_t payload_length = 0;
    int rc;

    rc = ntasi_aop_build_pdm_config(params, payload, sizeof(payload), &payload_length);
    if (rc != NTASI_AOP_OK)
        return rc;

    return ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, NTASI_AOP_PROP_PDM_CONFIG, payload,
                                    payload_length, out, capacity, out_length);
}

int ntasi_aop_build_decimator_message(const struct ntasi_aop_pdm_params *params,
                                      uint8_t *out, size_t capacity, size_t *out_length)
{
    uint8_t payload[NTASI_AOP_DECIMATOR_CONFIG_LEN];
    size_t payload_length = 0;
    int rc;

    rc = ntasi_aop_build_decimator_config(params, payload, sizeof(payload),
                                          &payload_length);
    if (rc != NTASI_AOP_OK)
        return rc;

    return ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, NTASI_AOP_PROP_DECIMATOR_CONFIG,
                                    payload, payload_length, out, capacity, out_length);
}

/* -- power-state walk ---------------------------------------------------- */

uint32_t ntasi_aop_pstate_fourcc(enum ntasi_aop_pstate state)
{
    switch (state) {
    case NTASI_AOP_PSTATE_OFF:
        return NTASI_AOP_POWER_STATE_OFF;
    case NTASI_AOP_PSTATE_IDLE:
        return NTASI_AOP_POWER_STATE_IDLE;
    case NTASI_AOP_PSTATE_ON:
        return NTASI_AOP_POWER_STATE_ON;
    default:
        return 0;
    }
}

int ntasi_aop_pstate_from_fourcc(uint32_t value, enum ntasi_aop_pstate *out)
{
    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    switch (value) {
    case NTASI_AOP_POWER_STATE_OFF:
        *out = NTASI_AOP_PSTATE_OFF;
        return NTASI_AOP_OK;
    case NTASI_AOP_POWER_STATE_IDLE:
        *out = NTASI_AOP_PSTATE_IDLE;
        return NTASI_AOP_OK;
    case NTASI_AOP_POWER_STATE_ON:
        *out = NTASI_AOP_PSTATE_ON;
        return NTASI_AOP_OK;
    default:
        return NTASI_AOP_ERR_UNSUPPORTED;
    }
}

int ntasi_aop_pstate_transition(enum ntasi_aop_pstate from, enum ntasi_aop_pstate to,
                                uint32_t *out_target_fourcc, uint32_t *out_unk1)
{
    uint32_t unk1;

    if (out_target_fourcc == NULL || out_unk1 == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    /*
     * Only single steps along off <-> idle <-> on are performed by either
     * reference implementation, and m1n1's notes are explicit that the
     * shutdown sequence must be walked in reverse rather than jumped.
     */
    if (from == NTASI_AOP_PSTATE_OFF && to == NTASI_AOP_PSTATE_IDLE)
        unk1 = 0u; /* aop_pcm_open: set_audio_power(POWER_STATE_IDLE, 0) */
    else if (from == NTASI_AOP_PSTATE_IDLE && to == NTASI_AOP_PSTATE_ON)
        unk1 = 1u; /* aop_pcm_open: set_audio_power(POWER_STATE_ON, 1)   */
    else if (from == NTASI_AOP_PSTATE_ON && to == NTASI_AOP_PSTATE_IDLE)
        unk1 = 1u; /* aop_pcm_close: set_audio_power(POWER_STATE_IDLE, 1) */
    else if (from == NTASI_AOP_PSTATE_IDLE && to == NTASI_AOP_PSTATE_OFF)
        unk1 = 0u; /* aop_pcm_close: set_audio_power(POWER_STATE_OFF, 0)  */
    else
        return NTASI_AOP_ERR_UNSUPPORTED;

    *out_target_fourcc = ntasi_aop_pstate_fourcc(to);
    *out_unk1 = unk1;
    return NTASI_AOP_OK;
}

/* -- AFK ring-buffer message decode ------------------------------------ */

void ntasi_aop_afk_rb_decode_init(uint64_t msg, uint32_t *out_size, uint32_t *out_offset)
{
    if (out_size != NULL)
        *out_size = (uint32_t)(((msg >> 16) & 0xFFFFu) * NTASI_AOP_AFK_RB_BLOCK_STEP);
    if (out_offset != NULL)
        *out_offset = (uint32_t)(((msg >> 32) & 0xFFFFu) * NTASI_AOP_AFK_RB_BLOCK_STEP);
}

uint32_t ntasi_aop_afk_rb_decode_getbuf_size(uint64_t msg)
{
    return (uint32_t)(((msg & 0xFFFF0000u) >> 16) * NTASI_AOP_AFK_RB_BLOCK_STEP);
}
