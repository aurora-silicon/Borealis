/* SPDX-License-Identifier: MIT */
#include "../AppleSdHostAdmaCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "AppleSdHostAdmaCore: FAIL: %s\n", message);
        ++failures;
    }
}

static void test_zero_copy_descriptor_build(void)
{
    _Alignas(16) struct ntasi_sdhost_adma2_v4_descriptor descriptors[4];
    const struct ntasi_sdhost_sg_element elements[] = {
        {UINT64_C(0x0000001012340000), 65536u},
        {UINT64_C(0x00000020abcdef00), 4096u},
    };
    size_t count = 0u;

    check(ntasi_sdhost_build_adma2_v4(descriptors, 4u, elements, 2u,
                                      69632u, &count) ==
              NTASI_SDHOST_ADMA_OK,
          "valid 64-bit scatter/gather list builds");
    check(count == 2u, "one descriptor is emitted per bounded element");
    check(descriptors[0].attributes ==
              (NTASI_SDHOST_ADMA2_VALID | NTASI_SDHOST_ADMA2_TRANSFER) &&
              descriptors[0].length == 0u,
          "64 KiB uses ADMA2 zero-length encoding");
    check(descriptors[0].address_low == 0x12340000u &&
              descriptors[0].address_high == 0x10u,
          "first physical payload address is preserved");
    check(descriptors[1].attributes ==
              (NTASI_SDHOST_ADMA2_VALID | NTASI_SDHOST_ADMA2_TRANSFER |
               NTASI_SDHOST_ADMA2_END) &&
              descriptors[1].length == 4096u &&
              descriptors[1].address_low == 0xabcdef00u &&
              descriptors[1].address_high == 0x20u,
          "last descriptor preserves address and carries END");
}

static void test_large_element_split(void)
{
    _Alignas(16) struct ntasi_sdhost_adma2_v4_descriptor descriptors[3];
    const struct ntasi_sdhost_sg_element element = {
        UINT64_C(0x0000000100000000), 65537u};
    size_t count = 0u;

    check(ntasi_sdhost_build_adma2_v4(descriptors, 3u, &element, 1u,
                                      65537u, &count) ==
              NTASI_SDHOST_ADMA_OK,
          "an element larger than one ADMA entry is split");
    check(count == 2u && descriptors[0].length == 0u &&
              descriptors[1].length == 1u &&
              descriptors[1].address_low == 0x00010000u &&
              (descriptors[1].attributes & NTASI_SDHOST_ADMA2_END) != 0u,
          "split descriptors cover the exact contiguous range");
}

static void test_table_needs_only_architectural_alignment(void)
{
    _Alignas(16) unsigned char storage[
        2u * sizeof(struct ntasi_sdhost_adma2_v4_descriptor) + 4u];
    struct ntasi_sdhost_adma2_v4_descriptor *descriptors =
        (struct ntasi_sdhost_adma2_v4_descriptor *)(void *)(storage + 4u);
    const struct ntasi_sdhost_sg_element element = {
        UINT64_C(0x2000), 512u};
    size_t count = 0u;

    check(((uintptr_t)descriptors & 3u) == 0u &&
              ((uintptr_t)descriptors & 15u) != 0u,
          "test table is 4-byte but not 16-byte aligned");
    check(ntasi_sdhost_build_adma2_v4(descriptors, 2u, &element, 1u,
                                      512u, &count) ==
              NTASI_SDHOST_ADMA_OK && count == 1u,
          "SDPORT-compatible table alignment is accepted");
}

static void test_rejections(void)
{
    _Alignas(16) struct ntasi_sdhost_adma2_v4_descriptor descriptors[2];
    struct ntasi_sdhost_sg_element element = {UINT64_C(0x1003), 512u};
    size_t count = 99u;

    check(ntasi_sdhost_build_adma2_v4(descriptors, 2u, &element, 1u, 512u,
                                      &count) ==
              NTASI_SDHOST_ADMA_ERR_ALIGNMENT,
          "unaligned DMA payload is rejected instead of bounced silently");
    element.address = UINT64_C(0x1000);
    element.length = 65537u;
    check(ntasi_sdhost_build_adma2_v4(descriptors, 1u, &element, 1u, 65537u,
                                      &count) ==
              NTASI_SDHOST_ADMA_ERR_CAPACITY,
          "descriptor capacity is enforced");
    element.length = 512u;
    check(ntasi_sdhost_build_adma2_v4(descriptors, 2u, &element, 1u, 1024u,
                                      &count) ==
              NTASI_SDHOST_ADMA_ERR_LENGTH,
          "scatter/gather byte total must match the SD transfer");
    check(ntasi_sdhost_build_adma2_v4(descriptors, SIZE_MAX, &element, 1u,
                                      512u, &count) ==
              NTASI_SDHOST_ADMA_ERR_CAPACITY,
          "descriptor-table byte-size overflow is rejected");
}

int main(void)
{
    test_zero_copy_descriptor_build();
    test_large_element_split();
    test_table_needs_only_architectural_alignment();
    test_rejections();
    if (failures != 0)
        return 1;
    puts("AppleSdHostAdmaCore: PASS");
    return 0;
}
