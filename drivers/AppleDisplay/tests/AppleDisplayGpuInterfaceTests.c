/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayGpuInterface.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct test_guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

_Static_assert(sizeof(void *) == 8, "the J414s ABI is ARM64-only");
_Static_assert(sizeof(struct apple_display_scanout_caps) == 64,
               "v1 capability ABI drift");
_Static_assert(offsetof(struct apple_display_scanout_caps, scanout_physical) == 24,
               "v1 physical-address offset drift");
_Static_assert(sizeof(struct apple_display_scanout_caps_v2) == 56,
               "v2 capability ABI drift");
_Static_assert(offsetof(struct apple_display_scanout_caps_v2, dva_window_base) == 40,
               "v2 DVA offset drift");
_Static_assert(sizeof(struct apple_display_gpu_interface_v1) == 16,
               "portable v1 function-table drift");
_Static_assert(sizeof(struct apple_display_gpu_interface_v2) == 40,
               "portable v2 function-table drift");

static int guid_equal(const struct test_guid *left,
                      const struct test_guid *right)
{
    size_t index;

    if (left->data1 != right->data1 || left->data2 != right->data2 ||
        left->data3 != right->data3) {
        return 0;
    }
    for (index = 0; index < sizeof(left->data4); ++index) {
        if (left->data4[index] != right->data4[index]) {
            return 0;
        }
    }
    return 1;
}

int main(void)
{
    const struct test_guid v1 =
        APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER;
    const struct test_guid v2 =
        APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER;
    const struct test_guid expected_v1 = {
        0xb5e8a7c4, 0x3d41, 0x4a08,
        {0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f},
    };
    const struct test_guid expected_v2 = {
        0x72f0f898, 0xe20d, 0x495d,
        {0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51},
    };

    if (!guid_equal(&v1, &expected_v1) || !guid_equal(&v2, &expected_v2) ||
        APPLE_DISPLAY_GPU_INTERFACE_VERSION_1 != 1u ||
        APPLE_DISPLAY_GPU_INTERFACE_VERSION_2 != 2u ||
        APPLE_DISPLAY_FMT_BGRA8888 != 1) {
        fputs("AppleDisplay GPU interface identity drift\n", stderr);
        return 1;
    }
    puts("AppleDisplay GPU interface ABI: PASS");
    return 0;
}
