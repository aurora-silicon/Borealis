/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_submit_plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct stream_builder {
    uint8_t data[32768];
    size_t size;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-submit-plan: FAIL: %s\n", what);
        exit(1);
    }
}

static void append(struct stream_builder *builder, uint16_t type,
                   uint16_t vdm_barrier, uint16_t cdm_barrier,
                   const void *payload, uint16_t payload_size)
{
    struct ntasi_kmd_uapi_cmd_header header = {
        .cmd_type = type,
        .size = payload_size,
        .vdm_barrier = vdm_barrier,
        .cdm_barrier = cdm_barrier,
    };

    check(builder->size + sizeof(header) + payload_size <= sizeof(builder->data),
          "test stream capacity");
    memcpy(builder->data + builder->size, &header, sizeof(header));
    builder->size += sizeof(header);
    if (payload_size != 0) {
        memcpy(builder->data + builder->size, payload, payload_size);
        builder->size += payload_size;
    }
}

static struct ntasi_kmd_uapi_cmd_render valid_render(void)
{
    struct ntasi_kmd_uapi_cmd_render render;

    memset(&render, 0, sizeof(render));
    render.width_px = 64;
    render.height_px = 32;
    render.layers = 1;
    render.utile_width_px = 32;
    render.utile_height_px = 16;
    render.samples = 1;
    render.sample_size_B = 8;
    render.vdm_ctrl_stream_base = UINT64_C(0x1500004000);
    return render;
}

static struct ntasi_kmd_uapi_cmd_compute valid_compute(void)
{
    struct ntasi_kmd_uapi_cmd_compute compute;

    memset(&compute, 0, sizeof(compute));
    compute.cdm_ctrl_stream_base = UINT64_C(0x1500010000);
    compute.cdm_ctrl_stream_end = UINT64_C(0x1500011000);
    return compute;
}

static void test_mixed_translation_plan(void)
{
    struct stream_builder builder = {0};
    struct ntasi_kmd_uapi_attachment vertex_attachment = {
        .pointer = UINT64_C(0x1500100000),
        .size = 129,
    };
    struct ntasi_kmd_uapi_attachment compute_attachment = {
        .pointer = UINT64_C(0x1500200000),
        .size = 128,
    };
    struct ntasi_kmd_uapi_cmd_render render = valid_render();
    struct ntasi_kmd_uapi_cmd_compute compute = valid_compute();
    struct ntasi_agx_submit_plan plan;

    append(&builder, NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS,
           NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
           &vertex_attachment, sizeof(vertex_attachment));
    append(&builder, NTASI_KMD_UAPI_CMD_RENDER,
           NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
           &render, sizeof(render));
    append(&builder, NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS,
           NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
           &compute_attachment, sizeof(compute_attachment));
    append(&builder, NTASI_KMD_UAPI_CMD_COMPUTE,
           1, NTASI_KMD_UAPI_BARRIER_NONE, &compute, sizeof(compute));

    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_OK,
          "build mixed render/compute plan");
    check(plan.stream_record_count == 4 && plan.hardware_command_count == 2 &&
              plan.notification_count == 3,
          "mixed stream counts");
    check(plan.command_count[0] == 1 && plan.command_count[1] == 2 &&
              plan.command_count[2] == 2,
          "ring counts include internal and explicit barriers");
    check(plan.event_count[0] == 1 && plan.event_count[1] == 1 &&
              plan.event_count[2] == 1 && plan.optional_vertex_init_count == 1,
          "stamp counts exclude barriers and expose optional InitBuffer");
    check(plan.commands[0].cmd_type == NTASI_KMD_UAPI_CMD_RENDER &&
              plan.commands[0].stream_index == 2 && plan.commands[0].flush_stamps &&
              plan.commands[0].attachments[0].count == 1 &&
              plan.commands[0].attachments[0].items[0].address ==
                  vertex_attachment.pointer &&
              plan.commands[0].attachments[0].items[0].cache_lines == 2 &&
              plan.commands[0].attachments[0].items[0].unk_c == 0x17 &&
              plan.commands[0].attachments[0].items[0].unk_e == 1,
          "render payload and attachment snapshot");
    check(plan.commands[1].cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE &&
              plan.commands[1].stream_index == 4 && plan.commands[1].flush_stamps &&
              plan.commands[1].explicit_barrier_mask == 1 &&
              plan.commands[1].explicit_barrier_index[0] == 1 &&
              plan.commands[1].explicit_barrier_index[1] ==
                  NTASI_KMD_UAPI_BARRIER_NONE &&
              plan.commands[1].attachments[0].count == 1,
          "compute plan carries prior-render barrier and attachments");
}

static void test_barrier_zero_prior_event(void)
{
    struct stream_builder builder = {0};
    struct ntasi_kmd_uapi_cmd_compute compute = valid_compute();
    struct ntasi_agx_submit_plan plan;

    append(&builder, NTASI_KMD_UAPI_CMD_COMPUTE, 0,
           NTASI_KMD_UAPI_BARRIER_NONE, &compute, sizeof(compute));
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_OK &&
              plan.commands[0].explicit_barrier_mask == 0 &&
              plan.command_count[2] == 1,
          "barrier zero is inert on a brand-new render subqueue");
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, true, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_OK &&
              plan.commands[0].explicit_barrier_mask == 1 &&
              plan.command_count[2] == 2,
          "barrier zero waits on a previous render event when present");
}

static void test_extensible_hardware_payload(void)
{
    struct stream_builder builder = {0};
    struct ntasi_kmd_uapi_cmd_render render = valid_render();
    uint8_t extended[sizeof(render) + 8];
    struct ntasi_agx_submit_plan plan;

    memset(extended, 0xcc, sizeof(extended));
    memcpy(extended, &render, sizeof(render));
    append(&builder, NTASI_KMD_UAPI_CMD_RENDER,
           NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
           extended, sizeof(extended));
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_OK && plan.commands[0].payload_size == sizeof(extended) &&
              plan.commands[0].payload.render.width_px == render.width_px,
          "unknown hardware payload tail is skipped");

    builder.size = 0;
    append(&builder, NTASI_KMD_UAPI_CMD_RENDER,
           NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
           &render, 160);
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_OK && plan.commands[0].payload.render.ts_vtx.start.handle == 0,
          "short hardware payload zero-fills missing tail");
}

static void test_fail_closed_and_atomic(void)
{
    struct stream_builder builder = {0};
    struct ntasi_kmd_uapi_attachment attachment = {
        .pointer = UINT64_C(0x1500100000),
        .size = 128,
        .flags = 1,
    };
    struct ntasi_agx_submit_plan plan;

    memset(&plan, 0xa5, sizeof(plan));
    append(&builder, NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS,
           NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
           &attachment, sizeof(attachment));
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_ERR_ATTACHMENT,
          "attachment flags rejected");
    check(((const uint8_t *)&plan)[0] == 0xa5 &&
              ((const uint8_t *)&plan)[sizeof(plan) - 1] == 0xa5,
          "failed preflight leaves output untouched");

    builder.size = 0;
    attachment.flags = 0;
    append(&builder, NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS, 0,
           NTASI_KMD_UAPI_BARRIER_NONE, &attachment, sizeof(attachment));
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_ERR_BARRIER,
          "synthetic command barrier rejected");
}

static void test_command_and_barrier_limits(void)
{
    struct stream_builder builder = {0};
    struct ntasi_kmd_uapi_cmd_compute compute = valid_compute();
    struct ntasi_agx_submit_plan plan;
    uint32_t i;

    append(&builder, NTASI_KMD_UAPI_CMD_COMPUTE,
           NTASI_KMD_UAPI_BARRIER_NONE, 1, &compute, sizeof(compute));
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_ERR_BARRIER,
          "forward barrier index rejected");

    builder.size = 0;
    for (i = 0; i < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS + 1; i++) {
        append(&builder, NTASI_KMD_UAPI_CMD_COMPUTE,
               NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE,
               &compute, sizeof(compute));
    }
    check(ntasi_agx_submit_plan_build(builder.data, builder.size, false, false, &plan) ==
              NTASI_AGX_SUBMIT_PLAN_ERR_COUNT,
          "65th hardware command rejected");
}

int main(void)
{
    test_mixed_translation_plan();
    test_barrier_zero_prior_event();
    test_extensible_hardware_payload();
    test_fail_closed_and_atomic();
    test_command_and_barrier_limits();
    printf("agx-submit-plan: UAPI payload/attachment/barrier translation contract passed\n");
    return 0;
}
