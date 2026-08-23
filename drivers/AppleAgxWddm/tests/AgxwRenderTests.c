/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "agxw_render.h"

static unsigned checks;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        fprintf(stderr, "agxw-render: FAIL: %s\n", message);
        __builtin_trap();
    }
}

static void test_success(void)
{
    const uint8_t command[] = {0x41u, 0x47u, 0x58u, 0x21u, 0x55u};
    uint8_t dma[sizeof(struct agxw_dma_header) + sizeof(command)];
    uint8_t private_data[sizeof(struct agxw_submit_private)];
    const struct agxw_dma_header *header;
    const struct agxw_submit_private *submit;
    struct agxw_render_build_result result;
    int status;

    memset(dma, 0xa5, sizeof(dma));
    memset(private_data, 0xa5, sizeof(private_data));
    memset(&result, 0xa5, sizeof(result));
    status = agxw_render_build(
        command, (uint32_t)sizeof(command), dma, (uint32_t)sizeof(dma),
        private_data, (uint32_t)sizeof(private_data), &result);
    header = (const struct agxw_dma_header *)dma;
    submit = (const struct agxw_submit_private *)private_data;

    check(status == AGXW_RENDER_BUILD_OK, "valid build succeeds");
    check(result.dma_bytes == sizeof(dma), "DMA byte count is exact");
    check(result.private_bytes == sizeof(private_data),
          "private byte count is exact");
    check(header->magic == AGXW_DMA_MAGIC, "DMA magic");
    check(header->header_size == sizeof(*header), "DMA header size");
    check(header->cmdbuf_size == sizeof(command), "command size");
    check(header->reserved == 0u, "DMA reserved field is zero");
    check(memcmp(dma + sizeof(*header), command, sizeof(command)) == 0,
          "command bytes are preserved");
    check(submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V2,
          "submit ABI version");
    check(submit->struct_size == sizeof(*submit), "submit struct size");
    check(submit->in_sync_count == 0u && submit->out_sync_count == 0u,
          "classic render emits no hidden synchronization");
    check(submit->result_allocation == 0u && submit->flags == 0u,
          "submit tail is zero");
}

static void test_failure_is_non_mutating(void)
{
    const uint8_t command[] = {1u, 2u, 3u, 4u};
    uint8_t dma[sizeof(struct agxw_dma_header) + sizeof(command)];
    uint8_t private_data[sizeof(struct agxw_submit_private)];
    uint8_t original_dma[sizeof(dma)];
    uint8_t original_private[sizeof(private_data)];
    struct agxw_render_build_result result;
    int status;

    memset(dma, 0x5a, sizeof(dma));
    memset(private_data, 0xc3, sizeof(private_data));
    memcpy(original_dma, dma, sizeof(dma));
    memcpy(original_private, private_data, sizeof(private_data));

    status = agxw_render_build(
        command, (uint32_t)sizeof(command), dma,
        (uint32_t)sizeof(dma) - 1u, private_data,
        (uint32_t)sizeof(private_data), &result);
    check(status == AGXW_RENDER_BUILD_ERR_DMA_SPACE,
          "short DMA buffer is classified");
    check(result.dma_bytes == 0u && result.private_bytes == 0u,
          "short DMA result is empty");
    check(memcmp(dma, original_dma, sizeof(dma)) == 0,
          "short DMA does not mutate output");
    check(memcmp(private_data, original_private, sizeof(private_data)) == 0,
          "short DMA does not mutate private output");

    status = agxw_render_build(
        command, (uint32_t)sizeof(command), dma, (uint32_t)sizeof(dma),
        private_data, (uint32_t)sizeof(private_data) - 1u, &result);
    check(status == AGXW_RENDER_BUILD_ERR_PRIVATE_SPACE,
          "short private buffer is classified");
    check(memcmp(dma, original_dma, sizeof(dma)) == 0,
          "short private buffer does not mutate DMA");
    check(memcmp(private_data, original_private, sizeof(private_data)) == 0,
          "short private buffer does not mutate private output");
}

static void test_arguments(void)
{
    uint8_t command = 0u;
    uint8_t dma[sizeof(struct agxw_dma_header) + 1u];
    uint8_t private_data[sizeof(struct agxw_submit_private)];
    struct agxw_render_build_result result;

    check(agxw_render_build(
              NULL, 1u, dma, (uint32_t)sizeof(dma), private_data,
              (uint32_t)sizeof(private_data), &result) ==
              AGXW_RENDER_BUILD_ERR_ARGUMENT,
          "null command rejected");
    check(agxw_render_build(
              &command, 0u, dma, (uint32_t)sizeof(dma), private_data,
              (uint32_t)sizeof(private_data), &result) ==
              AGXW_RENDER_BUILD_ERR_COMMAND,
          "empty command rejected");
    check(agxw_render_build(
              &command, AGXW_MAX_CMDBUF_BYTES + 1u, dma,
              (uint32_t)sizeof(dma), private_data,
              (uint32_t)sizeof(private_data), &result) ==
              AGXW_RENDER_BUILD_ERR_COMMAND,
          "oversized command rejected before reading it");
    check(agxw_render_build(
              &command, 1u, dma, (uint32_t)sizeof(dma), private_data,
              (uint32_t)sizeof(private_data), NULL) ==
              AGXW_RENDER_BUILD_ERR_ARGUMENT,
          "null result rejected");
}

int main(void)
{
    test_success();
    test_failure_is_non_mutating();
    test_arguments();
    printf("agxw-render: OK (%u checks)\n", checks);
    return 0;
}
