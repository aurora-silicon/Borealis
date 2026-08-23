/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stddef.h>
#include <stdio.h>

#define GPU_BACKING_POOL_ABI_HOST_TEST 1
#include "gpu_backing_pool_abi.h"
#include "agxw_backing_pool.h"

#define AGXW_ABI_FIELD(field) \
    _Static_assert(offsetof(struct agxw_backing_pool_v1, field) == \
                       offsetof(struct gpu_backing_pool_v1, field), \
                   "AGBP field drift: " #field)

_Static_assert(AGXW_BACKING_POOL_V1_SIGNATURE ==
                   GPU_BACKING_POOL_V1_SIGNATURE,
               "AGBP signature drift");
_Static_assert(AGXW_BACKING_POOL_V1_VERSION ==
                   GPU_BACKING_POOL_V1_VERSION,
               "AGBP version drift");
_Static_assert(AGXW_BACKING_POOL_V1_STRUCT_SIZE ==
                   GPU_BACKING_POOL_V1_STRUCT_SIZE,
               "AGBP structure-size drift");
_Static_assert(AGXW_BACKING_POOL_V1_RESERVATION_SIZE ==
                   GPU_BACKING_POOL_V1_RESERVATION_SIZE,
               "AGBP reservation drift");
_Static_assert(AGXW_BACKING_POOL_V1_REQUIRED_FLAGS ==
                   GPU_BACKING_POOL_V1_REQUIRED_FINAL_FLAGS,
               "AGBP final flags drift");
_Static_assert(sizeof(struct agxw_backing_pool_v1) ==
                   sizeof(struct gpu_backing_pool_v1),
               "AGBP structure drift");

AGXW_ABI_FIELD(signature);
AGXW_ABI_FIELD(version);
AGXW_ABI_FIELD(structure_size);
AGXW_ABI_FIELD(flags);
AGXW_ABI_FIELD(header_crc32);
AGXW_ABI_FIELD(reservation_base);
AGXW_ABI_FIELD(reservation_size);
AGXW_ABI_FIELD(data_base);
AGXW_ABI_FIELD(data_size);
AGXW_ABI_FIELD(guest_memory_base);
AGXW_ABI_FIELD(original_guest_top);
AGXW_ABI_FIELD(physical_memory_top);
AGXW_ABI_FIELD(page_shift);
AGXW_ABI_FIELD(page_count);
AGXW_ABI_FIELD(chip_id);
AGXW_ABI_FIELD(gpu_generation);
AGXW_ABI_FIELD(gpu_variant);
AGXW_ABI_FIELD(reserved0);
AGXW_ABI_FIELD(gpu_initdata_base);
AGXW_ABI_FIELD(gpu_initdata_size);
AGXW_ABI_FIELD(wireless_base);
AGXW_ABI_FIELD(wireless_size);
AGXW_ABI_FIELD(reserved1);

int main(void)
{
    puts("agxw-backing-pool-parity: PASS (m1n1/KMD ABI v1)");
    return 0;
}
