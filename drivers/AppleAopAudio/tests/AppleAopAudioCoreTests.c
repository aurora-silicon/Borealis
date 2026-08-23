/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Host tests for AppleAopAudioCore: the AOP microphone EPIC wire formats. */

#include <stdio.h>
#include <string.h>

#include "../AppleAopAudioCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static uint32_t rd32(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16) |
           ((uint32_t)p[off + 3] << 24);
}

static uint16_t rd16(const uint8_t *p, size_t off)
{
    return (uint16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1] << 8));
}

static uint64_t rd64(const uint8_t *p, size_t off)
{
    return (uint64_t)rd32(p, off) | ((uint64_t)rd32(p, off + 4) << 32);
}

static void test_fourcc(void)
{
    char out[4];

    /* Big-endian FourCCs, matching aop.rs's from_fourcc(). */
    check(ntasi_aop_fourcc("pdm0") == NTASI_AOP_DEV_PDM0);
    check(ntasi_aop_fourcc("lpai") == NTASI_AOP_DEV_LPAI);
    check(ntasi_aop_fourcc("hpai") == NTASI_AOP_DEV_HPAI);
    check(ntasi_aop_fourcc("idle") == NTASI_AOP_POWER_STATE_OFF);
    check(ntasi_aop_fourcc("pw1 ") == NTASI_AOP_POWER_STATE_IDLE);
    check(ntasi_aop_fourcc("pwrd") == NTASI_AOP_POWER_STATE_ON);
    check(ntasi_aop_fourcc(" POI") == NTASI_AOP_QE_MAGIC1);
    check(ntasi_aop_fourcc(" POA") == NTASI_AOP_QE_MAGIC2);
    check(ntasi_aop_fourcc("pll ") == NTASI_AOP_PDM_CLOCK_SOURCE);

    ntasi_aop_fourcc_decode(NTASI_AOP_DEV_PDM0, out);
    check(memcmp(out, "pdm0", 4) == 0);
    ntasi_aop_fourcc_decode(NTASI_AOP_POWER_STATE_IDLE, out);
    check(memcmp(out, "pw1 ", 4) == 0);
}

static void test_epic_header_roundtrip(void)
{
    struct ntasi_aop_epic_header in, out;
    uint8_t buf[NTASI_AOP_EPIC_HEADER_SIZE];

    memset(&in, 0, sizeof(in));
    in.version = 2;
    in.seq = 0x1234;
    in.timestamp = 0x0123456789abcdefull;
    in.length = 0x2c;
    in.sub_version = 4;
    in.category = NTASI_AOP_EPIC_CATEGORY_NOTIFY;
    in.subtype = NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL;
    in.tag = 0xbeef;
    in.inline_len = 0x40;

    check(ntasi_aop_epic_header_encode(&in, buf, sizeof(buf)) == NTASI_AOP_OK);
    memset(&out, 0, sizeof(out));
    check(ntasi_aop_epic_header_decode(buf, sizeof(buf), &out) == NTASI_AOP_OK);

    check(out.version == in.version);
    check(out.seq == in.seq);
    check(out.timestamp == in.timestamp);
    check(out.length == in.length);
    check(out.sub_version == in.sub_version);
    check(out.category == in.category);
    check(out.subtype == in.subtype);
    check(out.tag == in.tag);
    check(out.inline_len == in.inline_len);

    /* Exact byte offsets: the whole point of the seam. */
    check(buf[0x00] == 2);
    check(rd16(buf, 0x01) == 0x1234);
    check(rd64(buf, 0x08) == 0x0123456789abcdefull);
    check(rd32(buf, 0x10) == 0x2c);
    check(buf[0x14] == 4);
    check(buf[0x15] == NTASI_AOP_EPIC_CATEGORY_NOTIFY);
    check(rd16(buf, 0x16) == NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL);
    check(rd16(buf, 0x18) == 0xbeef);
    check(rd32(buf, 0x24) == 0x40);

    check(ntasi_aop_epic_header_encode(&in, buf, sizeof(buf) - 1) == NTASI_AOP_ERR_CAPACITY);
    check(ntasi_aop_epic_header_decode(buf, 4, &out) == NTASI_AOP_ERR_MALFORMED);
}

static void test_epic_build_notify(void)
{
    uint8_t buf[NTASI_AOP_EPIC_HEADER_SIZE];
    size_t i;

    check(ntasi_aop_epic_build_notify(7, NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL, 3, 632, buf,
                                      sizeof(buf)) == NTASI_AOP_OK);
    check(buf[NTASI_AOP_EPIC_OFF_VERSION] == NTASI_AOP_EPIC_VERSION);
    check(buf[NTASI_AOP_EPIC_OFF_SUB_VERSION] == NTASI_AOP_EPIC_SUB_VERSION);
    check(buf[NTASI_AOP_EPIC_OFF_CATEGORY] == NTASI_AOP_EPIC_CATEGORY_NOTIFY);
    check(rd16(buf, NTASI_AOP_EPIC_OFF_SEQ) == 7);
    check(rd16(buf, NTASI_AOP_EPIC_OFF_SUBTYPE) == NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL);
    check(rd16(buf, NTASI_AOP_EPIC_OFF_TAG) == 3);
    check(rd32(buf, NTASI_AOP_EPIC_OFF_LENGTH) == 632);
    check(rd32(buf, NTASI_AOP_EPIC_OFF_INLINE_LEN) == 0);
    /* timestamp and both pad regions stay zero. */
    check(rd64(buf, NTASI_AOP_EPIC_OFF_TIMESTAMP) == 0);
    for (i = 0x1c; i < 0x24; i++)
        check(buf[i] == 0);

    /* Tag 0 is the "no call" sentinel and must be refused. */
    check(ntasi_aop_epic_build_notify(0, 0x20, 0, 4, buf, sizeof(buf)) ==
          NTASI_AOP_ERR_ARGUMENT);
}

static void test_service_announce(void)
{
    uint8_t blob[NTASI_AOP_SERVICE_ANNOUNCE_LEN];
    struct ntasi_aop_service_announce svc;

    memset(blob, 0, sizeof(blob));
    memcpy(blob, "aop-audio", 9);
    blob[NTASI_AOP_SERVICE_OFF_CHANNEL] = 0x11;
    blob[NTASI_AOP_SERVICE_OFF_RETCODE] = 0x00;

    check(ntasi_aop_service_announce_parse(blob, sizeof(blob), &svc) == NTASI_AOP_OK);
    check(strcmp(svc.name, "aop-audio") == 0);
    check(svc.channel == 0x11);
    check(svc.retcode == 0);
    check(ntasi_aop_service_is_audio(&svc));

    /* A name that fills all 20 bytes must still terminate. */
    memset(blob, 'x', NTASI_AOP_SERVICE_NAME_LEN);
    check(ntasi_aop_service_announce_parse(blob, sizeof(blob), &svc) == NTASI_AOP_OK);
    check(strlen(svc.name) == NTASI_AOP_SERVICE_NAME_LEN);
    check(!ntasi_aop_service_is_audio(&svc));

    memcpy(blob, "als", 4);
    check(ntasi_aop_service_announce_parse(blob, sizeof(blob), &svc) == NTASI_AOP_OK);
    check(!ntasi_aop_service_is_audio(&svc));

    check(ntasi_aop_service_announce_parse(blob, 10, &svc) == NTASI_AOP_ERR_MALFORMED);
}

static void test_reply_parse(void)
{
    struct ntasi_aop_epic_header hdr;
    struct ntasi_aop_reply reply;
    uint8_t payload[8] = { 0x05, 0x00, 0x00, 0x00, 0xaa, 0xbb, 0xcc, 0xdd };

    memset(&hdr, 0, sizeof(hdr));
    hdr.category = NTASI_AOP_EPIC_CATEGORY_REPLY;
    hdr.subtype = NTASI_AOP_EPIC_SUBTYPE_RETCODE;
    hdr.tag = 1;

    check(ntasi_aop_reply_parse(&hdr, payload, sizeof(payload), &reply) == NTASI_AOP_OK);
    check(reply.retcode == 5);
    check(reply.data_length == 4);
    check(reply.data[0] == 0xaa);

    hdr.subtype = NTASI_AOP_EPIC_SUBTYPE_RETCODE_PAYLOAD;
    check(ntasi_aop_reply_parse(&hdr, payload, sizeof(payload), &reply) == NTASI_AOP_OK);
    hdr.subtype = NTASI_AOP_EPIC_SUBTYPE_STRING;
    check(ntasi_aop_reply_parse(&hdr, payload, sizeof(payload), &reply) == NTASI_AOP_OK);

    /* A report is not a reply. */
    hdr.category = NTASI_AOP_EPIC_CATEGORY_REPORT;
    check(ntasi_aop_reply_parse(&hdr, payload, sizeof(payload), &reply) ==
          NTASI_AOP_ERR_MISMATCH);

    hdr.category = NTASI_AOP_EPIC_CATEGORY_REPLY;
    hdr.subtype = 0x1234;
    check(ntasi_aop_reply_parse(&hdr, payload, sizeof(payload), &reply) ==
          NTASI_AOP_ERR_MISMATCH);

    hdr.subtype = NTASI_AOP_EPIC_SUBTYPE_RETCODE;
    check(ntasi_aop_reply_parse(&hdr, payload, 3, &reply) == NTASI_AOP_ERR_MALFORMED);

    hdr.tag = 0;
    check(ntasi_aop_reply_parse(&hdr, payload, sizeof(payload), &reply) ==
          NTASI_AOP_ERR_MALFORMED);
}

static void test_attach_device(void)
{
    uint8_t buf[NTASI_AOP_ATTACH_DEVICE_BUF_LEN];
    size_t length = 0;
    size_t i;

    check(ntasi_aop_build_attach_device(NTASI_AOP_DEV_PDM0, buf, sizeof(buf), &length) ==
          NTASI_AOP_OK);
    check(length == NTASI_AOP_ATTACH_DEVICE_BUF_LEN);
    check(rd32(buf, 0x00) == 0);
    check(rd32(buf, 0x04) == 0xFFFFFFFFu);
    check(rd32(buf, 0x08) == NTASI_AOP_CALLTYPE_AUDIO_ATTACH_DEVICE);
    check(rd64(buf, 0x20) == NTASI_AOP_ATTACH_DEVICE_WIRE_LEN);
    check(rd32(buf, 0x28) == NTASI_AOP_DEV_PDM0);
    check(rd32(buf, 0x2c) == 0);
    for (i = 0x0c; i < 0x20; i++)
        check(buf[i] == 0);

    /* `len` is always the buffer size minus the leading u32. */
    check(NTASI_AOP_ATTACH_DEVICE_WIRE_LEN == NTASI_AOP_ATTACH_DEVICE_BUF_LEN - 4u);

    check(ntasi_aop_build_attach_device(NTASI_AOP_DEV_HPAI, buf, 8, &length) ==
          NTASI_AOP_ERR_CAPACITY);
}

static void test_set_prop_prologue(void)
{
    uint8_t payload[16];
    uint8_t buf[NTASI_AOP_SET_PROP_PROLOGUE + 16];
    size_t length = 0;

    memset(payload, 0xa5, sizeof(payload));
    check(ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, NTASI_AOP_PROP_PDM_CONFIG, payload,
                                   sizeof(payload), buf, sizeof(buf),
                                   &length) == NTASI_AOP_OK);
    check(length == sizeof(buf));
    check(rd32(buf, 0x04) == 0xFFFFFFFFu);
    check(rd32(buf, 0x08) == NTASI_AOP_CALLTYPE_AUDIO_SET_PROP);
    /* aop_audio.rs: len = size_of::<T>() + 0x30, i.e. total - 4. */
    check(rd32(buf, 0x20) == sizeof(payload) + NTASI_AOP_SET_PROP_LEN_BIAS);
    check(rd32(buf, 0x20) == (uint32_t)(length - 4u));
    check(rd32(buf, 0x28) == NTASI_AOP_DEV_PDM0);
    check(rd32(buf, 0x2c) == NTASI_AOP_PROP_PDM_CONFIG);
    check(rd32(buf, 0x30) == sizeof(payload));
    check(memcmp(buf + NTASI_AOP_SET_PROP_PROLOGUE, payload, sizeof(payload)) == 0);

    check(ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, 200, payload, sizeof(payload), buf,
                                   sizeof(buf) - 1, &length) == NTASI_AOP_ERR_CAPACITY);
    check(ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, 200, payload, 0, buf, sizeof(buf),
                                   &length) == NTASI_AOP_ERR_ARGUMENT);
}

static void test_power_setting(void)
{
    uint8_t buf[NTASI_AOP_POWER_SETTING_LEN];
    uint8_t msg[NTASI_AOP_POWER_MESSAGE_LEN];
    size_t length = 0;
    size_t i;

    /* repr(C, packed(4)) over u32,u32,u32,[u8;8],u32,u32,[u8;20] == 48. */
    check(NTASI_AOP_POWER_SETTING_LEN == 48u);

    check(ntasi_aop_build_power_setting(NTASI_AOP_DEV_HPAI, 7, NTASI_AOP_POWER_STATE_ON, 1,
                                        buf, sizeof(buf), &length) == NTASI_AOP_OK);
    check(length == NTASI_AOP_POWER_SETTING_LEN);
    check(rd32(buf, 0x00) == NTASI_AOP_DEV_HPAI);
    check(rd32(buf, 0x04) == 7);
    check(rd32(buf, 0x08) == 0);
    check(rd32(buf, 0x14) == NTASI_AOP_POWER_STATE_ON);
    check(rd32(buf, 0x18) == 1);
    for (i = 0x1c; i < NTASI_AOP_POWER_SETTING_LEN; i++)
        check(buf[i] == 0);

    /* Undocumented power states are refused rather than forwarded. */
    check(ntasi_aop_build_power_setting(NTASI_AOP_DEV_HPAI, 1, 0x64656164u, 0, buf,
                                        sizeof(buf), &length) == NTASI_AOP_ERR_ARGUMENT);

    check(ntasi_aop_build_power_message(3, NTASI_AOP_POWER_STATE_IDLE, 0, msg, sizeof(msg),
                                        &length) == NTASI_AOP_OK);
    check(length == NTASI_AOP_POWER_MESSAGE_LEN);
    check(rd32(msg, 0x28) == NTASI_AOP_DEV_HPAI);
    check(rd32(msg, 0x2c) == NTASI_AOP_PROP_POWER_SETTING);
    check(rd32(msg, 0x30) == NTASI_AOP_POWER_SETTING_LEN);
    /* Both the outer and inner dev_id are hpai (aop_audio.rs:397-405). */
    check(rd32(msg, NTASI_AOP_SET_PROP_PROLOGUE + 0x00) == NTASI_AOP_DEV_HPAI);
    check(rd32(msg, NTASI_AOP_SET_PROP_PROLOGUE + 0x14) == NTASI_AOP_POWER_STATE_IDLE);
}

static void test_lpai_channel_config(void)
{
    uint8_t buf[NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN];
    uint8_t msg[NTASI_AOP_LPAI_MESSAGE_LEN];
    size_t length = 0;

    check(ntasi_aop_build_lpai_channel_config(buf, sizeof(buf), &length) == NTASI_AOP_OK);
    check(length == 16u);
    check(rd32(buf, 0x00) == 7);
    check(rd32(buf, 0x04) == 7);
    check(rd32(buf, 0x08) == 1);
    check(rd32(buf, 0x0c) == 7);

    check(ntasi_aop_build_lpai_message(msg, sizeof(msg), &length) == NTASI_AOP_OK);
    check(rd32(msg, 0x28) == NTASI_AOP_DEV_LPAI);
    check(rd32(msg, 0x2c) == NTASI_AOP_PROP_LPAI_CHANNEL);
    check(rd32(msg, 0x30) == 16u);
}

static void test_tap_count(void)
{
    /*
     * The resolution of the "100 vs 120 coefficients" question.  Both J414s
     * tables are reproduced exactly by the filterLengths rule.
     */
    check(ntasi_aop_pdm_tap_count(0x00542c47u) == 100u); /* dc-2400000, 400 bytes */
    check(ntasi_aop_pdm_tap_count(0x00542c11u) == 73u);  /* dc-800000,  292 bytes */
    check(ntasi_aop_pdm_tap_count(0) == 0);
    /* The high byte is not part of the packing. */
    check(ntasi_aop_pdm_tap_count(0xff542c47u) == 100u);
    /* Odd lengths round up: each stage stores ceil(L / 2) taps. */
    check(ntasi_aop_pdm_tap_count(0x00000003u) == 2u);
    check(ntasi_aop_pdm_tap_count(0x00000004u) == 2u);
}

static void test_coefficient_table_shape(void)
{
    uint32_t taps = ntasi_aop_pdm_tap_count(NTASI_AOP_FILTER_LENGTHS);
    size_t i;

    check(taps == 100u);
    check(NTASI_AOP_PDM_COEFF_BYTES == 480u);
    /* The compiled-in table is the ADT's 100 taps plus 20 zero slots. */
    for (i = taps * 4u; i < NTASI_AOP_PDM_COEFF_BYTES; i++)
        check(ntasi_aop_pdm_coefficients[i] == 0);
    /* ... and the tap region is not all zero. */
    check(ntasi_aop_pdm_coefficients[0] == 0x88);
    check(ntasi_aop_pdm_coefficients[taps * 4u - 1u] == 0x06);
}

static void test_pdm_params_validation(void)
{
    struct ntasi_aop_pdm_params params;

    ntasi_aop_pdm_params_default(&params);
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_OK);
    check(params.coefficient_count == 100u);
    check(params.channel_count == 3u);
    check(params.filter_lengths == NTASI_AOP_FILTER_LENGTHS);

    /* A tap count that disagrees with filterLengths must fail closed. */
    params.coefficient_count = 120u;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_MISMATCH);
    params.coefficient_count = 73u;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_MISMATCH);

    ntasi_aop_pdm_params_default(&params);
    params.coefficient_count = 0;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_CAPACITY);
    params.coefficient_count = NTASI_AOP_PDM_COEFF_SLOTS + 1u;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_CAPACITY);

    /* Padding that is not padding is corruption, not a shorter table. */
    ntasi_aop_pdm_params_default(&params);
    params.coefficients[NTASI_AOP_PDM_COEFF_BYTES - 1u] = 1;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_MALFORMED);

    ntasi_aop_pdm_params_default(&params);
    params.channel_count = 2;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_UNSUPPORTED);

    ntasi_aop_pdm_params_default(&params);
    params.bytes_per_sample = 3;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_UNSUPPORTED);

    ntasi_aop_pdm_params_default(&params);
    params.ratio2 = 0;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_UNSUPPORTED);

    ntasi_aop_pdm_params_default(&params);
    params.pdm_frequency = 0;
    check(ntasi_aop_pdm_params_validate(&params) == NTASI_AOP_ERR_UNSUPPORTED);

    check(ntasi_aop_pdm_params_validate(NULL) == NTASI_AOP_ERR_ARGUMENT);
}

static void test_apdm_roundtrip(void)
{
    struct ntasi_aop_pdm_params params, decoded;
    uint8_t blob[NTASI_AOP_APDM_MAX_LEN];
    size_t length = 0;

    ntasi_aop_pdm_params_default(&params);
    check(ntasi_aop_apdm_encode(&params, blob, sizeof(blob), &length) == NTASI_AOP_OK);
    check(length == NTASI_AOP_APDM_HEADER_LEN + 400u);
    check(rd32(blob, 0x00) == NTASI_AOP_APDM_MAGIC);
    check(memcmp(blob, "APDM", 4) == 0);
    check(rd16(blob, 0x04) == 1);
    check(rd16(blob, 0x06) == NTASI_AOP_APDM_HEADER_LEN);
    check(rd32(blob, 0x08) == (uint32_t)length);
    check(rd32(blob, 0x14) == NTASI_AOP_PDM_CLOCK_SOURCE);
    check(rd32(blob, 0x30) == NTASI_AOP_FILTER_LENGTHS);
    check(blob[0x34] == NTASI_AOP_DECIMATION_RATIO1);
    check(blob[0x37] == 3);

    check(ntasi_aop_apdm_parse(blob, length, &decoded) == NTASI_AOP_OK);
    check(decoded.coefficient_count == params.coefficient_count);
    check(memcmp(decoded.coefficients, params.coefficients,
                 NTASI_AOP_PDM_COEFF_BYTES) == 0);
    check(decoded.filter_lengths == params.filter_lengths);
    check(decoded.latency == params.latency);
    check(decoded.mic_turn_on_time_ms == params.mic_turn_on_time_ms);
    check(decoded.mic_settle_time_ms == params.mic_settle_time_ms);

    /* Fail-closed decoding. */
    check(ntasi_aop_apdm_parse(blob, 4, &decoded) == NTASI_AOP_ERR_MALFORMED);
    blob[0] = 'X';
    check(ntasi_aop_apdm_parse(blob, length, &decoded) == NTASI_AOP_ERR_MALFORMED);
    blob[0] = 'A';
    blob[0x04] = 2;
    check(ntasi_aop_apdm_parse(blob, length, &decoded) == NTASI_AOP_ERR_UNSUPPORTED);
    blob[0x04] = 1;
    /* Truncate the coefficient blob so it no longer matches filterLengths. */
    blob[0x08] = (uint8_t)((NTASI_AOP_APDM_HEADER_LEN + 396u) & 0xffu);
    check(ntasi_aop_apdm_parse(blob, length, &decoded) == NTASI_AOP_ERR_MISMATCH);
}

static void test_pdm_config(void)
{
    struct ntasi_aop_pdm_params params;
    uint8_t buf[NTASI_AOP_PDM_CONFIG_LEN];
    uint8_t msg[NTASI_AOP_PDM_MESSAGE_LEN];
    size_t length = 0;
    size_t i;

    /* Size assertion transcribed from aop_audio.rs's static_assert!. */
    check(NTASI_AOP_PDM_CONFIG_LEN == 632u);

    ntasi_aop_pdm_params_default(&params);
    check(ntasi_aop_build_pdm_config(&params, buf, sizeof(buf), &length) == NTASI_AOP_OK);
    check(length == NTASI_AOP_PDM_CONFIG_LEN);

    check(rd32(buf, 0x00) == NTASI_AOP_PDM_BYTES_PER_SAMPLE);
    check(rd32(buf, 0x04) == NTASI_AOP_PDM_CLOCK_SOURCE);
    check(rd32(buf, 0x08) == NTASI_AOP_PDM_FREQUENCY);
    check(rd32(buf, 0x0c) == NTASI_AOP_PDMC_FREQUENCY);
    check(rd32(buf, 0x10) == NTASI_AOP_PDM_SLOW_CLOCK_SPEED);
    check(rd32(buf, 0x14) == NTASI_AOP_PDM_FAST_CLOCK_SPEED);
    check(rd32(buf, 0x18) == NTASI_AOP_PDM_CHANNEL_POLARITY);
    check(rd32(buf, 0x1c) == NTASI_AOP_PDM_CHANNEL_PHASE);
    check(rd32(buf, 0x20) == NTASI_AOP_PDM_UNK1);
    check(rd16(buf, 0x24) == 0);
    check(buf[0x26] == NTASI_AOP_DECIMATION_RATIO1);
    check(buf[0x27] == NTASI_AOP_DECIMATION_RATIO2);
    check(buf[0x28] == NTASI_AOP_DECIMATION_RATIO3);
    check(buf[0x29] == 0);
    check(rd32(buf, 0x2a) == NTASI_AOP_FILTER_LENGTHS);
    check(rd32(buf, 0x2e) == NTASI_AOP_PDM_COEFF_SLOTS);
    check(memcmp(buf + 0x32, ntasi_aop_pdm_coefficients, NTASI_AOP_PDM_COEFF_BYTES) == 0);
    check(rd32(buf, 0x32 + NTASI_AOP_PDM_COEFF_BYTES) == 1);
    check(rd32(buf, 0x36 + NTASI_AOP_PDM_COEFF_BYTES) == NTASI_AOP_PDM_MIC_TURN_ON_MS);
    for (i = 0x3a + NTASI_AOP_PDM_COEFF_BYTES; i < 0x4a + NTASI_AOP_PDM_COEFF_BYTES; i++)
        check(buf[i] == 0);
    check(rd32(buf, 0x4a + NTASI_AOP_PDM_COEFF_BYTES) == 1);
    check(rd32(buf, 0x4e + NTASI_AOP_PDM_COEFF_BYTES) == NTASI_AOP_PDM_MIC_SETTLE_MS);
    for (i = 0x52 + NTASI_AOP_PDM_COEFF_BYTES; i < NTASI_AOP_PDM_CONFIG_LEN; i++)
        check(buf[i] == 0);

    check(ntasi_aop_build_pdm_message(&params, msg, sizeof(msg), &length) == NTASI_AOP_OK);
    check(length == NTASI_AOP_PDM_MESSAGE_LEN);
    check(rd32(msg, 0x28) == NTASI_AOP_DEV_PDM0);
    check(rd32(msg, 0x2c) == NTASI_AOP_PROP_PDM_CONFIG);
    check(rd32(msg, 0x30) == NTASI_AOP_PDM_CONFIG_LEN);
    check(rd32(msg, 0x20) == NTASI_AOP_PDM_CONFIG_LEN + NTASI_AOP_SET_PROP_LEN_BIAS);

    /* A parameter set that fails validation must not reach the wire. */
    params.coefficient_count = 99;
    check(ntasi_aop_build_pdm_config(&params, buf, sizeof(buf), &length) ==
          NTASI_AOP_ERR_MISMATCH);
}

static void test_decimator_config(void)
{
    struct ntasi_aop_pdm_params params;
    uint8_t buf[NTASI_AOP_DECIMATOR_CONFIG_LEN];
    uint8_t msg[NTASI_AOP_DECIMATOR_MESSAGE_LEN];
    size_t length = 0;

    check(NTASI_AOP_DECIMATOR_CONFIG_LEN == 496u);

    ntasi_aop_pdm_params_default(&params);
    check(ntasi_aop_build_decimator_config(&params, buf, sizeof(buf), &length) ==
          NTASI_AOP_OK);
    check(length == NTASI_AOP_DECIMATOR_CONFIG_LEN);
    check(rd32(buf, 0x00) == NTASI_AOP_DECIMATOR_LATENCY);
    check(buf[0x04] == NTASI_AOP_DECIMATION_RATIO1);
    check(buf[0x05] == NTASI_AOP_DECIMATION_RATIO2);
    check(buf[0x06] == NTASI_AOP_DECIMATION_RATIO3);
    check(buf[0x07] == 0);
    check(rd32(buf, 0x08) == NTASI_AOP_FILTER_LENGTHS);
    check(rd32(buf, 0x0c) == NTASI_AOP_PDM_COEFF_SLOTS);
    check(memcmp(buf + 0x10, ntasi_aop_pdm_coefficients, NTASI_AOP_PDM_COEFF_BYTES) == 0);

    check(ntasi_aop_build_decimator_message(&params, msg, sizeof(msg), &length) ==
          NTASI_AOP_OK);
    check(rd32(msg, 0x28) == NTASI_AOP_DEV_PDM0);
    check(rd32(msg, 0x2c) == NTASI_AOP_PROP_DECIMATOR_CONFIG);
    check(rd32(msg, 0x30) == NTASI_AOP_DECIMATOR_CONFIG_LEN);
}

static void test_pstate_walk(void)
{
    enum ntasi_aop_pstate state;
    uint32_t target = 0;
    uint32_t unk1 = 0xffffffffu;

    check(ntasi_aop_pstate_fourcc(NTASI_AOP_PSTATE_OFF) == NTASI_AOP_POWER_STATE_OFF);
    check(ntasi_aop_pstate_fourcc(NTASI_AOP_PSTATE_IDLE) == NTASI_AOP_POWER_STATE_IDLE);
    check(ntasi_aop_pstate_fourcc(NTASI_AOP_PSTATE_ON) == NTASI_AOP_POWER_STATE_ON);

    check(ntasi_aop_pstate_from_fourcc(NTASI_AOP_POWER_STATE_ON, &state) == NTASI_AOP_OK);
    check(state == NTASI_AOP_PSTATE_ON);
    check(ntasi_aop_pstate_from_fourcc(0x64656164u, &state) == NTASI_AOP_ERR_UNSUPPORTED);

    /* The four transitions aop_pcm_open/close actually perform. */
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_OFF, NTASI_AOP_PSTATE_IDLE, &target,
                                      &unk1) == NTASI_AOP_OK);
    check(target == NTASI_AOP_POWER_STATE_IDLE && unk1 == 0);
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_IDLE, NTASI_AOP_PSTATE_ON, &target,
                                      &unk1) == NTASI_AOP_OK);
    check(target == NTASI_AOP_POWER_STATE_ON && unk1 == 1);
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_ON, NTASI_AOP_PSTATE_IDLE, &target,
                                      &unk1) == NTASI_AOP_OK);
    check(target == NTASI_AOP_POWER_STATE_IDLE && unk1 == 1);
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_IDLE, NTASI_AOP_PSTATE_OFF, &target,
                                      &unk1) == NTASI_AOP_OK);
    check(target == NTASI_AOP_POWER_STATE_OFF && unk1 == 0);

    /* Skipping a step is refused: m1n1's notes are explicit about the walk. */
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_OFF, NTASI_AOP_PSTATE_ON, &target,
                                      &unk1) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_ON, NTASI_AOP_PSTATE_OFF, &target,
                                      &unk1) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_pstate_transition(NTASI_AOP_PSTATE_ON, NTASI_AOP_PSTATE_ON, &target,
                                      &unk1) == NTASI_AOP_ERR_UNSUPPORTED);
}

static void test_afk_message_shapes(void)
{
    uint32_t size = 0;
    uint32_t offset = 0;

    /* aop.rs:254-255 -- INIT_RX/INIT_TX. */
    ntasi_aop_afk_rb_decode_init(0x0000000200030000ull, &size, &offset);
    check(size == 3u * NTASI_AOP_AFK_RB_BLOCK_STEP);
    check(offset == 2u * NTASI_AOP_AFK_RB_BLOCK_STEP);

    /* aop.rs:312 -- GETBUF; a different expression, deliberately. */
    check(ntasi_aop_afk_rb_decode_getbuf_size(0x0000000000040000ull) ==
          4u * NTASI_AOP_AFK_RB_BLOCK_STEP);
}

int main(void)
{
    test_fourcc();
    test_epic_header_roundtrip();
    test_epic_build_notify();
    test_service_announce();
    test_reply_parse();
    test_attach_device();
    test_set_prop_prologue();
    test_power_setting();
    test_lpai_channel_config();
    test_tap_count();
    test_coefficient_table_shape();
    test_pdm_params_validation();
    test_apdm_roundtrip();
    test_pdm_config();
    test_decimator_config();
    test_pstate_walk();
    test_afk_message_shapes();

    if (failures != 0) {
        printf("apple-aop-audio-core: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-aop-audio-core: ok\n");
    return 0;
}
