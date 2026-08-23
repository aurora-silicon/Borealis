/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_compute_work.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-compute-work: FAIL: %s\n", what);
        exit(1);
    }
}

static uint16_t get_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64le(const uint8_t *p)
{
    return (uint64_t)get_u32le(p) | ((uint64_t)get_u32le(p + 4) << 32);
}

static void setup(struct ntasi_agx_g14x_compute_config *config,
                  struct ntasi_agx_g14x_compute_buffers *buffers,
                  struct ntasi_agx_submit_attachment_set *attachments,
                  uint8_t *work, uint8_t *micro)
{
    memset(config, 0, sizeof(*config));
    memset(buffers, 0, sizeof(*buffers));
    memset(attachments, 0, sizeof(*attachments));
    memset(work, 0xa5, NTASI_AGX_G14X_COMPUTE_WORK_SIZE);
    memset(micro, 0xa5, NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE);

    config->work_command_dva = UINT64_C(0xffffffae10000000);
    config->microsequence_dva = UINT64_C(0xffffffae10001000);
    config->notifier_dva = UINT64_C(0xffffffae10002000);
    config->queue_info_dva = UINT64_C(0xffffffae10003000);
    config->stats_dva = UINT64_C(0xffffffae10004000);
    config->preempt_dva = UINT64_C(0xffffffae10008000);
    config->preempt_size = NTASI_AGX_T6020_COMPUTE_PREEMPT_SIZE;
    config->timestamps_dva = UINT64_C(0xffffffae10034000);
    config->stamp_dva = UINT64_C(0xffffffae10035000);
    config->fw_stamp_dva = UINT64_C(0xffffffae10035004);
    config->queue_id = 0x1234;
    config->vm_slot = 7;
    config->counter = UINT64_C(0x1122334455667788);
    config->event_seq = UINT64_C(0x0102030405060708);
    config->stamp_value = 0xa1b2c300;
    config->event_slot = 42;
    config->flush_stamps = true;
    config->cdm_ctrl_stream_base = UINT64_C(0x1500010000);
    config->cdm_ctrl_stream_end = UINT64_C(0x1500011000);
    config->usc_exec_base = UINT64_C(0x1100000000);
    config->helper_binary = 0x98001;
    config->helper_data = UINT64_C(0x1500020000);
    config->helper_cfg = 0x40;
    config->sampler_heap = UINT64_C(0x1500030000);
    config->sampler_count = 9;
    config->attachments = attachments;

    attachments->count = 1;
    attachments->items[0].address = UINT64_C(0x1500040000);
    attachments->items[0].cache_lines = 3;
    attachments->items[0].unk_c = 0x17;
    attachments->items[0].unk_e = 1;

    buffers->work_command.data = work;
    buffers->work_command.size = NTASI_AGX_G14X_COMPUTE_WORK_SIZE;
    buffers->microsequence.data = micro;
    buffers->microsequence.size = NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE;
}

static void test_without_timestamps(void)
{
    struct ntasi_agx_g14x_compute_config config;
    struct ntasi_agx_g14x_compute_buffers buffers;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_COMPUTE_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE];
    uint64_t preempt2;
    uint32_t i;

    setup(&config, &buffers, &attachments, work, micro);
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_OK,
          "materialize G14X compute work without user timestamps");
    check(get_u32le(work) == 3 && get_u64le(work + 4) == config.counter &&
              get_u32le(work + 0x10) == config.vm_slot &&
              get_u64le(work + NTASI_AGX_G14X_CP_NOTIFIER) == config.notifier_dva,
          "RunCompute prefix");

    preempt2 = config.preempt_dva + NTASI_AGX_T6020_COMPUTE_PREEMPT1_SIZE;
    {
        const uint32_t numbers[NTASI_AGX_G14X_COMPUTE_REGISTER_COUNT] = {
            0x1a510, 0x1a420, 0x1a4d0, 0x1a4d8, 0x1a4e0, 0x1a4e8,
            0x10071, 0x11841, 0x11849, 0x11f81, 0x1a440, 0x12091,
        };
        const uint64_t values[NTASI_AGX_G14X_COMPUTE_REGISTER_COUNT] = {
            config.preempt_dva, config.cdm_ctrl_stream_base, preempt2,
            preempt2 + 8, preempt2 + 16, preempt2 + 24,
            config.usc_exec_base, config.helper_binary, config.helper_data,
            config.helper_cfg, 0x24201, 0,
        };

        for (i = 0; i < NTASI_AGX_G14X_COMPUTE_REGISTER_COUNT; i++) {
            check(get_u32le(work + NTASI_AGX_G14X_CP_REGISTERS + i * 12u) ==
                          numbers[i] &&
                      get_u64le(work + NTASI_AGX_G14X_CP_REGISTERS + i * 12u + 4) ==
                          values[i],
                  "source-pinned G14X register table");
        }
    }
    check(get_u64le(work + NTASI_AGX_G14X_CP_REGISTERS_ADDR) ==
                  config.work_command_dva + NTASI_AGX_G14X_CP_REGISTERS &&
              get_u16le(work + NTASI_AGX_G14X_CP_REGISTER_COUNT) == 12 &&
              get_u16le(work + NTASI_AGX_G14X_CP_REGISTER_LENGTH) == 144,
          "RegisterArray self pointer/count/length");
    check(get_u64le(work + NTASI_AGX_G14X_CP_MICROSEQUENCE) ==
                  config.microsequence_dva &&
              get_u32le(work + NTASI_AGX_G14X_CP_MICROSEQUENCE_SIZE) ==
                  NTASI_AGX_G14X_COMPUTE_MICROSEQ_SIZE,
          "microsequence pointer and no-timestamp size");
    check(get_u64le(work + NTASI_AGX_G14X_CP_JOB_PARAMS2 + 0x28) ==
                  config.preempt_dva &&
              get_u64le(work + NTASI_AGX_G14X_CP_JOB_PARAMS2 + 0x30) ==
                  config.cdm_ctrl_stream_end &&
              get_u32le(work + NTASI_AGX_G14X_CP_JOB_PARAMS2 + 0x58) == 0x24201,
          "JobParameters2 G14X fields");
    check(get_u64le(work + NTASI_AGX_G14X_CP_JOB_META + 4) == config.stamp_dva &&
              get_u64le(work + NTASI_AGX_G14X_CP_JOB_META + 0xc) ==
                  config.fw_stamp_dva &&
              get_u32le(work + NTASI_AGX_G14X_CP_JOB_META + 0x14) ==
                  config.stamp_value &&
              get_u32le(work + NTASI_AGX_G14X_CP_JOB_META + 0x20) == 1 &&
              get_u32le(work + NTASI_AGX_G14X_CP_JOB_META + 0x28) ==
                  (uint32_t)config.event_seq,
          "JobMeta stamp and sequence fields");
    check(get_u32le(micro) == 0x29 &&
              get_u64le(micro + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_CP_REGISTERS &&
              get_u64le(micro + 0x16c) == config.notifier_dva + 0xa8 &&
              get_u32le(micro + 0x174) == 0x02 &&
              get_u32le(micro + 0x178) == 0x2a &&
              get_u32le(micro + 0x178 + 0x58) == (uint32_t)(int32_t)-0x178 &&
              get_u32le(micro + 0x1f4) == 0x40000018,
          "minimal Start/Wait2/Finalize/Retire microsequence");
    check(get_u64le(micro + 0x178 + 0x6d) ==
                  config.work_command_dva + NTASI_AGX_G14X_CP_UNK_FLAG &&
              get_u32le(micro + 0x178 + 0x5c) == 1,
          "finalize flag pointer and attachment marker");
}

static void test_with_timestamps(void)
{
    struct ntasi_agx_g14x_compute_config config;
    struct ntasi_agx_g14x_compute_buffers buffers;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_COMPUTE_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE];

    setup(&config, &buffers, &attachments, work, micro);
    config.user_timestamp_start_dva = UINT64_C(0x1500050000);
    config.user_timestamp_end_dva = UINT64_C(0x1500050008);
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_OK,
          "materialize G14X compute work with user timestamps");
    check(get_u32le(work + NTASI_AGX_G14X_CP_MICROSEQUENCE_SIZE) ==
                  NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE &&
              get_u64le(work + NTASI_AGX_G14X_CP_USER_TIMESTAMP_POINTERS) ==
                  config.user_timestamp_start_dva &&
              get_u64le(work + NTASI_AGX_G14X_CP_USER_TIMESTAMP_POINTERS + 8) ==
                  config.user_timestamp_end_dva,
          "timestamp-enabled WorkCommand pointers");
    check(get_u32le(micro + 0x174) == 0x80000019 &&
              get_u64le(micro + 0x174 + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS &&
              get_u32le(micro + 0x1b0) == 0x02 &&
              get_u32le(micro + 0x1b4) == 0x19 &&
              get_u64le(micro + 0x1b4 + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS + 8 &&
              get_u32le(micro + 0x1f0) == 0x2a &&
              get_u32le(micro + 0x1f0 + 0x58) == (uint32_t)(int32_t)-0x1f0 &&
              get_u32le(micro + 0x26c) == 0x40000018,
          "timestamp Start/Timestamp/Wait2/Timestamp/Finalize/Retire sequence");
}

static void test_fail_closed_atomicity(void)
{
    struct ntasi_agx_g14x_compute_config config;
    struct ntasi_agx_g14x_compute_buffers buffers;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_COMPUTE_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE];

    setup(&config, &buffers, &attachments, work, micro);
    config.cdm_ctrl_stream_end = config.cdm_ctrl_stream_base;
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_ERR_STREAM,
          "empty control-stream range rejected");
    check(work[0] == 0xa5 && work[sizeof(work) - 1] == 0xa5 &&
              micro[0] == 0xa5 && micro[sizeof(micro) - 1] == 0xa5,
          "failed stream preflight mutates no output");

    setup(&config, &buffers, &attachments, work, micro);
    config.event_slot = 128;
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_ERR_ARGUMENT,
          "event slot outside the 128-slot firmware table rejected");
    check(work[0] == 0xa5 && micro[0] == 0xa5,
          "event-slot rejection is atomic");

    setup(&config, &buffers, &attachments, work, micro);
    config.microsequence_dva = config.work_command_dva + 0x100;
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_ERR_OVERLAP,
          "overlapping firmware output DVAs rejected");
    check(work[0] == 0xa5 && micro[0] == 0xa5,
          "overlap rejection is atomic");

    setup(&config, &buffers, &attachments, work, micro);
    buffers.microsequence.data = work + 8;
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_ERR_OVERLAP,
          "overlapping CPU outputs rejected");
}

int main(void)
{
    check(ntasi_agx_g14x_compute_microsequence_size(false) == 0x1f8 &&
              ntasi_agx_g14x_compute_microsequence_size(true) == 0x270,
          "versioned microsequence sizes");
    test_without_timestamps();
    test_with_timestamps();
    test_fail_closed_atomicity();
    printf("agx-compute-work: exact G14X/V13_5 RunCompute+microsequence layout passed\n");
    return 0;
}
