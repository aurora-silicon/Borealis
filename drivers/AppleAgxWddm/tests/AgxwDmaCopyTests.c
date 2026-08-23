/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_dma_copy.h"

#define REGION_COUNT 8u
#define REGION_BYTES NTASI_AGX_UAT_PAGE_SIZE

struct region {
    uint64_t physical;
    uint8_t bytes[REGION_BYTES];
};

struct fixture {
    struct region regions[REGION_COUNT];
    size_t count;
    uint64_t ttbat;
    uint64_t gpu_base;
    uint32_t vm_id;
};

static int checks;

static void check(int condition, const char *what)
{
    checks++;
    if (!condition) {
        fprintf(stderr, "agxw-dma-copy: FAIL: %s\n", what);
        exit(1);
    }
}

static struct region *add_region(struct fixture *fixture, uint64_t physical)
{
    struct region *region;

    check(fixture->count < REGION_COUNT, "fixture region capacity");
    region = &fixture->regions[fixture->count++];
    memset(region, 0, sizeof(*region));
    region->physical = physical;
    return region;
}

static struct region *find_region(struct fixture *fixture, uint64_t physical,
                                  size_t size)
{
    size_t index;

    for (index = 0u; index < fixture->count; index++) {
        struct region *region = &fixture->regions[index];
        uint64_t offset;

        if (physical < region->physical)
            continue;
        offset = physical - region->physical;
        if (offset <= REGION_BYTES && size <= REGION_BYTES - (size_t)offset)
            return region;
    }
    return NULL;
}

static int read_physical(void *context, uint64_t physical, void *destination,
                         size_t size)
{
    struct fixture *fixture = (struct fixture *)context;
    struct region *region = find_region(fixture, physical, size);

    if (region == NULL || destination == NULL)
        return -1;
    memcpy(destination, region->bytes + (size_t)(physical - region->physical),
           size);
    return 0;
}

static int read64(void *context, uint64_t physical, uint64_t *value)
{
    return read_physical(context, physical, value, sizeof(*value));
}

static void put64(struct fixture *fixture, uint64_t physical, uint64_t value)
{
    struct region *region = find_region(fixture, physical, sizeof(value));

    check(region != NULL, "put64 target exists");
    memcpy(region->bytes + (size_t)(physical - region->physical),
           &value, sizeof(value));
}

static uint64_t encode_pte(uint64_t physical, uint8_t os)
{
    struct ntasi_agx_uat_prot protection;
    uint64_t pte = 0u;

    memset(&protection, 0, sizeof(protection));
    protection.os = os;
    protection.ap = 0u;
    protection.uxn = 1u;
    protection.pxn = 1u;
    protection.attridx = 0u;
    protection.sh = 3u;
    protection.ng = 1u;
    check(ntasi_agx_uat_pte_encode(
              &ntasi_agx_uat_params_g13g14, physical, &protection, &pte) ==
              NTASI_AGX_UAT_OK,
          "PTE encodes");
    return pte;
}

static void fixture_init(struct fixture *fixture)
{
    const uint64_t root = UINT64_C(0x20000);
    const uint64_t l2 = UINT64_C(0x24000);
    const uint64_t l3 = UINT64_C(0x28000);
    const uint64_t data0 = UINT64_C(0x30000);
    const uint64_t data1 = UINT64_C(0x34000);
    unsigned index1;
    unsigned index2;
    unsigned index3;

    memset(fixture, 0, sizeof(*fixture));
    fixture->ttbat = UINT64_C(0x10000);
    fixture->gpu_base = UINT64_C(0x100000000);
    fixture->vm_id = 1u;
    add_region(fixture, fixture->ttbat);
    add_region(fixture, root);
    add_region(fixture, l2);
    add_region(fixture, l3);
    add_region(fixture, data0);
    add_region(fixture, data1);

    put64(fixture,
          fixture->ttbat + ntasi_agx_uat_ttbat_off(fixture->vm_id, 0u),
          ntasi_agx_uat_ttbr_encode(root, (uint16_t)fixture->vm_id));
    index1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, fixture->gpu_base, 1u);
    index2 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, fixture->gpu_base, 2u);
    index3 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, fixture->gpu_base, 3u);
    put64(fixture, root + (uint64_t)index1 * 8u, encode_pte(l2, 1u));
    put64(fixture, l2 + (uint64_t)index2 * 8u, encode_pte(l3, 1u));
    put64(fixture, l3 + (uint64_t)index3 * 8u, encode_pte(data0, 1u));
    put64(fixture, l3 + (uint64_t)(index3 + 1u) * 8u,
          encode_pte(data1, 1u));
}

static struct agxw_dma_copy_source source_for(struct fixture *fixture)
{
    struct agxw_dma_copy_source source;

    memset(&source, 0, sizeof(source));
    source.read64 = read64;
    source.read = read_physical;
    source.context = fixture;
    source.ttbat_physical = fixture->ttbat;
    source.vm_id = fixture->vm_id;
    return source;
}

static void write_gpu_bytes(struct fixture *fixture, uint64_t gpu_va,
                            const void *bytes, size_t size)
{
    const uint8_t *source = (const uint8_t *)bytes;
    size_t written = 0u;

    while (written < size) {
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        struct region *region;
        size_t chunk;

        check(ntasi_agx_uat_walk(
                  &ntasi_agx_uat_params_g13g14, read64, fixture,
                  fixture->ttbat, fixture->vm_id, gpu_va + written,
                  &physical, &leaf) == NTASI_AGX_UAT_OK,
              "test GPU address translates");
        (void)leaf;
        region = find_region(fixture, physical, 1u);
        check(region != NULL, "test GPU data region exists");
        chunk = REGION_BYTES - (size_t)(physical - region->physical);
        if (chunk > size - written)
            chunk = size - written;
        memcpy(region->bytes + (size_t)(physical - region->physical),
               source + written, chunk);
        written += chunk;
    }
}

static void test_cross_page_fetch(void)
{
    struct fixture fixture;
    struct agxw_dma_copy_source source;
    struct agxw_dma_header header;
    struct agxw_dma_header observed;
    uint8_t payload[97];
    uint8_t output[97];
    uint64_t failure = 0u;
    uint64_t gpu_va;
    size_t index;

    fixture_init(&fixture);
    source = source_for(&fixture);
    for (index = 0u; index < sizeof(payload); index++)
        payload[index] = (uint8_t)(index ^ 0x5au);
    memset(&header, 0, sizeof(header));
    header.magic = AGXW_DMA_MAGIC;
    header.header_size = sizeof(header);
    header.cmdbuf_size = sizeof(payload);
    gpu_va = fixture.gpu_base + NTASI_AGX_UAT_PAGE_SIZE - 8u;
    write_gpu_bytes(&fixture, gpu_va, &header, sizeof(header));
    write_gpu_bytes(&fixture, gpu_va + sizeof(header), payload,
                    sizeof(payload));

    memset(output, 0, sizeof(output));
    check(agxw_dma_fetch_command(
              &source, gpu_va, (uint32_t)(sizeof(header) + sizeof(payload)),
              output, sizeof(output), &observed, &failure) ==
              AGXW_DMA_COPY_OK,
          "cross-page DMA command fetch succeeds");
    check(memcmp(output, payload, sizeof(payload)) == 0,
          "cross-page payload is exact");
    check(observed.cmdbuf_size == sizeof(payload), "header returned");
    check(failure == gpu_va + sizeof(header) + sizeof(payload),
          "success cursor reaches end");
}

static void test_fail_closed_inputs(void)
{
    struct fixture fixture;
    struct agxw_dma_copy_source source;
    struct agxw_dma_header header;
    uint8_t output[32];
    uint64_t gpu_va;
    unsigned index3;

    fixture_init(&fixture);
    source = source_for(&fixture);
    memset(&header, 0, sizeof(header));
    header.magic = AGXW_DMA_MAGIC;
    header.header_size = sizeof(header);
    header.cmdbuf_size = sizeof(output);
    gpu_va = fixture.gpu_base;
    write_gpu_bytes(&fixture, gpu_va, &header, sizeof(header));
    write_gpu_bytes(&fixture, gpu_va + sizeof(header), output, sizeof(output));

    check(agxw_dma_fetch_command(
              &source, gpu_va, sizeof(header) + sizeof(output) - 1u,
              output, sizeof(output), &header, NULL) ==
              AGXW_DMA_COPY_ERR_HEADER,
          "declared/header size mismatch rejected");
    check(agxw_dma_fetch_command(
              &source, gpu_va, sizeof(header) + sizeof(output),
              output, sizeof(output) - 1u, &header, NULL) ==
              AGXW_DMA_COPY_ERR_HEADER,
          "small destination rejected");

    index3 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, fixture.gpu_base, 3u);
    put64(&fixture, UINT64_C(0x28000) + (uint64_t)index3 * 8u,
          encode_pte(UINT64_C(0x30000), 0u));
    check(agxw_dma_copy_from_gpu(
              &source, gpu_va, output, sizeof(output), NULL) ==
              AGXW_DMA_COPY_ERR_PERMISSION,
          "firmware-owned/non-GPU-readable mapping rejected");

    source.vm_id = 0u;
    check(agxw_dma_copy_from_gpu(
              &source, gpu_va, output, sizeof(output), NULL) ==
              AGXW_DMA_COPY_ERR_ARGUMENT,
          "context zero rejected for WDDM user DMA");
    source.vm_id = fixture.vm_id;
    check(agxw_dma_copy_from_gpu(
              &source, UINT64_MAX - 3u, output, sizeof(output), NULL) ==
              AGXW_DMA_COPY_ERR_RANGE,
          "GPU VA overflow rejected");
    check(agxw_dma_copy_from_gpu(
              &source, AGXW_VM_KERNEL_CARVEOUT_BASE, output,
              sizeof(output), NULL) == AGXW_DMA_COPY_ERR_RANGE,
          "kernel/firmware carveout cannot be read as user DMA");
    check(agxw_dma_copy_from_gpu(
              &source, AGXW_VM_USER_END - 8u, output,
              sizeof(output), NULL) == AGXW_DMA_COPY_ERR_RANGE,
          "user-window overrun rejected before translation");
}

static void test_partial_copy_reports_first_untranslated_va(void)
{
    struct fixture fixture;
    struct agxw_dma_copy_source source;
    uint8_t output[16];
    uint64_t gpu_va;
    uint64_t failure = 0u;
    unsigned index3;

    fixture_init(&fixture);
    source = source_for(&fixture);
    gpu_va = fixture.gpu_base + NTASI_AGX_UAT_PAGE_SIZE - 8u;
    index3 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, fixture.gpu_base, 3u);
    put64(&fixture,
          UINT64_C(0x28000) + (uint64_t)(index3 + 1u) * 8u, 0u);
    memset(output, 0xa5, sizeof(output));

    check(agxw_dma_copy_from_gpu(
              &source, gpu_va, output, sizeof(output), &failure) ==
              AGXW_DMA_COPY_ERR_TRANSLATION,
          "unmapped second page fails the bounded copy");
    check(failure == fixture.gpu_base + NTASI_AGX_UAT_PAGE_SIZE,
          "failure cursor identifies first byte of unmapped page");
    check(output[0] == 0u && output[7] == 0u,
          "mapped prefix was copied before the translation fault");
    check(output[8] == 0xa5u && output[15] == 0xa5u,
          "unmapped suffix was never touched");
}

int main(void)
{
    test_cross_page_fetch();
    test_fail_closed_inputs();
    test_partial_copy_reports_first_untranslated_va();
    printf("agxw-dma-copy: OK (%d checks)\n", checks);
    return 0;
}
