/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_compute_work.h"

#include <limits.h>
#include <string.h>

#define CP_TAG_RUN_COMPUTE 3u
#define CP_START_COMPUTE 0x29u
#define CP_FINALIZE_COMPUTE 0x2au
#define CP_WAIT_FOR_IDLE2 0x02u
#define CP_TIMESTAMP_START 0x80000019u
#define CP_TIMESTAMP_END 0x00000019u
#define CP_RETIRE_STAMP 0x40000018u

#define CP_START_SIZE 0x174u
#define CP_TIMESTAMP_SIZE 0x03cu
#define CP_FINALIZE_SIZE 0x07cu
#define CP_NOTIFIER_UNK_BUF 0x0a8u

struct byte_range {
    uint64_t start;
    uint64_t end;
};

static void put_u16le(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_u64le(uint8_t *p, uint64_t value)
{
    volatile uint8_t *bytes = p;

    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
    bytes[4] = (uint8_t)(value >> 32);
    bytes[5] = (uint8_t)(value >> 40);
    bytes[6] = (uint8_t)(value >> 48);
    bytes[7] = (uint8_t)(value >> 56);
}

static bool range_init(struct byte_range *range, uint64_t start, uint64_t size,
                       uint64_t alignment)
{
    if (start == 0 || size == 0 || (start & (alignment - 1u)) != 0 ||
        start > UINT64_MAX - size)
        return false;
    range->start = start;
    range->end = start + size;
    return true;
}

static bool cpu_range_init(struct byte_range *range, const uint8_t *start,
                           size_t size)
{
    uintptr_t address = (uintptr_t)start;

    if (start == NULL || size == 0 || address > UINTPTR_MAX - size)
        return false;
    range->start = (uint64_t)address;
    range->end = (uint64_t)(address + size);
    return true;
}

static bool ranges_overlap(const struct byte_range *a, const struct byte_range *b)
{
    return a->start < b->end && b->start < a->end;
}

size_t ntasi_agx_g14x_compute_microsequence_size(bool has_user_timestamps)
{
    return has_user_timestamps ? NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE :
                                 NTASI_AGX_G14X_COMPUTE_MICROSEQ_SIZE;
}

static int validate(const struct ntasi_agx_g14x_compute_config *config,
                    const struct ntasi_agx_g14x_compute_buffers *buffers,
                    size_t micro_size)
{
    struct byte_range dvas[9];
    struct byte_range cpus[2];
    size_t i;
    size_t j;

    if (config == NULL || buffers == NULL || config->attachments == NULL ||
        buffers->work_command.data == NULL || buffers->microsequence.data == NULL ||
        buffers->work_command.size < NTASI_AGX_G14X_COMPUTE_WORK_SIZE ||
        buffers->microsequence.size < micro_size || config->queue_id == 0 ||
        config->vm_slot == 0 || config->vm_slot >= 64 || config->event_slot >= 128 ||
        config->attachments->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS ||
        config->preempt_size < NTASI_AGX_T6020_COMPUTE_PREEMPT_SIZE ||
        config->sampler_count == UINT32_MAX ||
        (config->sampler_count != 0 && config->sampler_heap == 0))
        return NTASI_AGX_COMPUTE_WORK_ERR_ARGUMENT;

    if (config->cdm_ctrl_stream_base == 0 || config->cdm_ctrl_stream_end == 0 ||
        config->cdm_ctrl_stream_base >= config->cdm_ctrl_stream_end ||
        config->usc_exec_base == 0)
        return NTASI_AGX_COMPUTE_WORK_ERR_STREAM;

    if (!range_init(&dvas[0], config->work_command_dva,
                    NTASI_AGX_G14X_COMPUTE_WORK_SIZE, 8) ||
        !range_init(&dvas[1], config->microsequence_dva, micro_size, 4) ||
        !range_init(&dvas[2], config->notifier_dva, 0xb0, 8) ||
        !range_init(&dvas[3], config->queue_info_dva, 0xb0, 8) ||
        !range_init(&dvas[4], config->stats_dva, 0x3000, 8) ||
        !range_init(&dvas[5], config->preempt_dva, config->preempt_size, 8) ||
        !range_init(&dvas[6], config->timestamps_dva, 16, 8) ||
        !range_init(&dvas[7], config->stamp_dva, 4, 4) ||
        !range_init(&dvas[8], config->fw_stamp_dva, 4, 4) ||
        !cpu_range_init(&cpus[0], buffers->work_command.data,
                        NTASI_AGX_G14X_COMPUTE_WORK_SIZE) ||
        !cpu_range_init(&cpus[1], buffers->microsequence.data, micro_size))
        return NTASI_AGX_COMPUTE_WORK_ERR_RANGE;

    for (i = 0; i < sizeof(dvas) / sizeof(dvas[0]); i++) {
        for (j = i + 1; j < sizeof(dvas) / sizeof(dvas[0]); j++) {
            if (ranges_overlap(&dvas[i], &dvas[j]))
                return NTASI_AGX_COMPUTE_WORK_ERR_OVERLAP;
        }
    }
    if (ranges_overlap(&cpus[0], &cpus[1]))
        return NTASI_AGX_COMPUTE_WORK_ERR_OVERLAP;

    if ((config->user_timestamp_start_dva != 0 &&
         (config->user_timestamp_start_dva & 7u) != 0) ||
        (config->user_timestamp_end_dva != 0 &&
         (config->user_timestamp_end_dva & 7u) != 0))
        return NTASI_AGX_COMPUTE_WORK_ERR_RANGE;

    return NTASI_AGX_COMPUTE_WORK_OK;
}

int ntasi_agx_g14x_compute_work_validate(
    const struct ntasi_agx_g14x_compute_config *config,
    const struct ntasi_agx_g14x_compute_buffers *buffers)
{
    bool has_user_timestamps;

    if (config == NULL)
        return NTASI_AGX_COMPUTE_WORK_ERR_ARGUMENT;
    has_user_timestamps = config->user_timestamp_start_dva != 0 ||
                          config->user_timestamp_end_dva != 0;
    return validate(config, buffers,
                    ntasi_agx_g14x_compute_microsequence_size(
                        has_user_timestamps));
}

static void put_register(uint8_t *work, uint32_t index, uint32_t number,
                         uint64_t value)
{
    uint8_t *entry = work + NTASI_AGX_G14X_CP_REGISTERS + index * 12u;

    put_u32le(entry, number);
    put_u64le(entry + 4, value);
}

static void put_attachments(uint8_t *p,
                            const struct ntasi_agx_submit_attachment_set *attachments)
{
    uint32_t i;

    for (i = 0; i < attachments->count; i++) {
        const struct ntasi_agx_submit_attachment *a = &attachments->items[i];
        uint8_t *entry = p + i * 16u;

        put_u64le(entry, a->address);
        put_u32le(entry + 8, a->cache_lines);
        put_u16le(entry + 12, a->unk_c);
        put_u16le(entry + 14, a->unk_e);
    }
    put_u32le(p + 0x100, attachments->count);
}

static void put_timestamp(uint8_t *op,
                          const struct ntasi_agx_g14x_compute_config *config,
                          bool start)
{
    put_u32le(op, start ? CP_TIMESTAMP_START : CP_TIMESTAMP_END);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G14X_CP_COMMAND_TIME);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS);
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS +
                  (start ? 0u : 8u));
    put_u64le(op + 0x1c, config->queue_info_dva);
    put_u64le(op + 0x24,
              config->work_command_dva + NTASI_AGX_G14X_CP_USER_TIMESTAMP_POINTERS);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G14X_CP_CONTEXT_STORE_REQ);
    /* uuid and trailing padding remain zero. */
}

static size_t put_microsequence(uint8_t *micro,
                                const struct ntasi_agx_g14x_compute_config *config,
                                bool has_user_timestamps)
{
    uint8_t *start = micro;
    uint8_t *op = start;
    uint8_t *finalize;

    put_u32le(op, CP_START_COMPUTE);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G14X_CP_UNK_POINTEE);
    /* job_params1 at +0x0c is NULL on G14X. */
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G14X_CP_REGISTERS);
    put_u64le(op + 0x1c, config->stats_dva);
    put_u64le(op + 0x24, config->queue_info_dva);
    put_u32le(op + 0x2c, config->vm_slot);
    put_u32le(op + 0x30, 1);
    put_u32le(op + 0x34, config->queue_id);
    put_u64le(op + 0x38, config->event_seq);
    put_u64le(op + 0x44,
              config->work_command_dva + NTASI_AGX_G14X_CP_JOB_PARAMS2);
    put_attachments(op + 0x54, config->attachments);
    put_u64le(op + 0x15c,
              config->work_command_dva + NTASI_AGX_G14X_CP_UNK_FLAG);
    put_u64le(op + 0x164, config->counter);
    put_u64le(op + 0x16c, config->notifier_dva + CP_NOTIFIER_UNK_BUF);
    op += CP_START_SIZE;

    if (has_user_timestamps) {
        put_timestamp(op, config, true);
        op += CP_TIMESTAMP_SIZE;
    }

    put_u32le(op, CP_WAIT_FOR_IDLE2);
    op += 4;

    if (has_user_timestamps) {
        put_timestamp(op, config, false);
        op += CP_TIMESTAMP_SIZE;
    }

    finalize = op;
    put_u32le(finalize, CP_FINALIZE_COMPUTE);
    put_u64le(finalize + 0x04, config->stats_dva);
    put_u64le(finalize + 0x0c, config->queue_info_dva);
    put_u32le(finalize + 0x14, config->vm_slot);
    put_u64le(finalize + 0x18,
              config->work_command_dva + NTASI_AGX_G14X_CP_JOB_PARAMS2);
    put_u64le(finalize + 0x28, config->fw_stamp_dva);
    put_u32le(finalize + 0x30, config->stamp_value);
    put_u32le(finalize + 0x58,
              (uint32_t)(-(int32_t)(finalize - start)));
    put_u32le(finalize + 0x5c, config->attachments->count != 0 ? 1u : 0u);
    put_u64le(finalize + 0x6d,
              config->work_command_dva + NTASI_AGX_G14X_CP_UNK_FLAG);
    op += CP_FINALIZE_SIZE;

    put_u32le(op, CP_RETIRE_STAMP);
    op += 4;
    return (size_t)(op - start);
}

int ntasi_agx_g14x_compute_work_init(
    const struct ntasi_agx_g14x_compute_config *config,
    const struct ntasi_agx_g14x_compute_buffers *buffers)
{
    uint8_t *work;
    uint8_t *jp2;
    uint8_t *encoder;
    uint8_t *meta;
    uint64_t preempt2;
    bool has_user_timestamps;
    size_t micro_size;
    size_t written;
    int rc;

    if (config == NULL)
        return NTASI_AGX_COMPUTE_WORK_ERR_ARGUMENT;
    has_user_timestamps = config->user_timestamp_start_dva != 0 ||
                          config->user_timestamp_end_dva != 0;
    micro_size = ntasi_agx_g14x_compute_microsequence_size(has_user_timestamps);
    rc = validate(config, buffers, micro_size);
    if (rc != NTASI_AGX_COMPUTE_WORK_OK)
        return rc;

    work = buffers->work_command.data;
    memset(work, 0, NTASI_AGX_G14X_COMPUTE_WORK_SIZE);
    memset(buffers->microsequence.data, 0, micro_size);

    put_u32le(work, CP_TAG_RUN_COMPUTE);
    put_u64le(work + 0x04, config->counter);
    put_u32le(work + 0x10, config->vm_slot);
    put_u64le(work + NTASI_AGX_G14X_CP_NOTIFIER, config->notifier_dva);

    preempt2 = config->preempt_dva + NTASI_AGX_T6020_COMPUTE_PREEMPT1_SIZE;
    put_register(work, 0, 0x1a510, config->preempt_dva);
    put_register(work, 1, 0x1a420, config->cdm_ctrl_stream_base);
    put_register(work, 2, 0x1a4d0, preempt2);
    put_register(work, 3, 0x1a4d8, preempt2 + 8);
    put_register(work, 4, 0x1a4e0, preempt2 + 16);
    put_register(work, 5, 0x1a4e8, preempt2 + 24);
    put_register(work, 6, 0x10071, config->usc_exec_base);
    put_register(work, 7, 0x11841, config->helper_binary);
    put_register(work, 8, 0x11849, config->helper_data);
    put_register(work, 9, 0x11f81, config->helper_cfg);
    put_register(work, 10, 0x1a440, 0x24201);
    put_register(work, 11, 0x12091, 0);
    put_u64le(work + NTASI_AGX_G14X_CP_REGISTERS_ADDR,
              config->work_command_dva + NTASI_AGX_G14X_CP_REGISTERS);
    put_u16le(work + NTASI_AGX_G14X_CP_REGISTER_COUNT,
              NTASI_AGX_G14X_COMPUTE_REGISTER_COUNT);
    put_u16le(work + NTASI_AGX_G14X_CP_REGISTER_LENGTH,
              NTASI_AGX_G14X_COMPUTE_REGISTER_COUNT * 12u);

    put_u64le(work + NTASI_AGX_G14X_CP_MICROSEQUENCE,
              config->microsequence_dva);
    put_u32le(work + NTASI_AGX_G14X_CP_MICROSEQUENCE_SIZE,
              (uint32_t)micro_size);

    jp2 = work + NTASI_AGX_G14X_CP_JOB_PARAMS2;
    put_u64le(jp2 + 0x28, config->preempt_dva);
    put_u64le(jp2 + 0x30, config->cdm_ctrl_stream_end);
    put_u32le(jp2 + 0x58, 0x24201);

    encoder = work + NTASI_AGX_G14X_CP_ENCODER_PARAMS;
    put_u32le(encoder + 0x14, UINT32_MAX);
    put_u64le(encoder + 0x18, config->sampler_heap);
    put_u32le(encoder + 0x20, config->sampler_count);
    put_u32le(encoder + 0x24, config->sampler_count + 1u);

    meta = work + NTASI_AGX_G14X_CP_JOB_META;
    put_u64le(meta + 0x04, config->stamp_dva);
    put_u64le(meta + 0x0c, config->fw_stamp_dva);
    put_u32le(meta + 0x14, config->stamp_value);
    put_u32le(meta + 0x18, config->event_slot);
    put_u32le(meta + 0x20, config->flush_stamps ? 1u : 0u);
    put_u32le(meta + 0x28, (uint32_t)config->event_seq);

    put_u64le(work + NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS,
              config->timestamps_dva);
    put_u64le(work + NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS + 8,
              config->timestamps_dva + 8);
    put_u64le(work + NTASI_AGX_G14X_CP_USER_TIMESTAMP_POINTERS,
              config->user_timestamp_start_dva);
    put_u64le(work + NTASI_AGX_G14X_CP_USER_TIMESTAMP_POINTERS + 8,
              config->user_timestamp_end_dva);
    work[NTASI_AGX_G14X_CP_CLIENT_SEQUENCE] = (uint8_t)config->queue_id;

    written = put_microsequence(buffers->microsequence.data, config,
                                has_user_timestamps);
    return written == micro_size ? NTASI_AGX_COMPUTE_WORK_OK :
                                   NTASI_AGX_COMPUTE_WORK_ERR_ARGUMENT;
}
