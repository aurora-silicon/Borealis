/* SPDX-License-Identifier: MIT */
#include "agxw_profile.h"
#include "agxw_contract.h"
#include "agxw_vm.h"

static const struct agxw_hardware_profile profiles[] = {
    {AGXW_PROFILE_G14,
     {39, 0},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_VM_KERNEL_START,
     AGXW_VM_ADDRESS_END,
     0,
     0},
    {AGXW_PROFILE_J813,
     {42, 42},
     UINT64_C(0x1000000000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     UINT64_C(0x1000000000),
     UINT64_C(0x1800000000),
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000)},
};

const struct agxw_hardware_profile *agxw_profile_lookup(uint32_t id)
{
    return id < sizeof(profiles) / sizeof(profiles[0]) ? &profiles[id] : NULL;
}

int agxw_profile_valid(const struct agxw_hardware_profile *profile)
{
    /* Only immutable source-defined profiles; never dereference a foreign
     * pointer to decide whether that pointer was valid. */
    return profile == &profiles[0] || profile == &profiles[1];
}

int agxw_profile_user_range(const struct agxw_hardware_profile *profile,
                            uint64_t address, uint64_t size)
{
    uint64_t end;
    if (!agxw_profile_valid(profile) || size == 0 || size > UINT64_MAX - address)
        return 0;
    end = address + size;
    if (address < profile->user_start || end > profile->user_end)
        return 0;
    if (profile->id == AGXW_PROFILE_G14)
    {
        /* Preserve the established G14 command admission exactly. */
        return !(address <
                     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE &&
                 AGXW_VM_KERNEL_CARVEOUT_BASE < end);
    }
    return end <= profile->private_start || address >= profile->private_end;
}
