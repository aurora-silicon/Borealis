/* SPDX-License-Identifier: MIT */
#ifndef AGXW_PROFILE_H
#define AGXW_PROFILE_H
#include "agx_uat.h"

/* Requested software geometry, not proof of connected hardware identity.
 * Public source: Linux e50ba38b, asahi/{pgtable.rs,m5/drm.rs,m5/vm_layout.rs};
 * Mesa 3d7e4883, src/asahi/lib/agx_m5_va.h. See integration/agx-wddm-profile. */
enum agxw_profile_id
{
    AGXW_PROFILE_G14 = 0,
    AGXW_PROFILE_J813 = 1
};
struct agxw_hardware_profile
{
    uint32_t id;
    struct ntasi_agx_uat_params uat;
    uint64_t user_start, user_end;
    uint64_t private_start, private_end;
    uint64_t compact_end, data_start;
};
const struct agxw_hardware_profile *agxw_profile_lookup(uint32_t id);
int agxw_profile_valid(const struct agxw_hardware_profile *profile);
int agxw_profile_user_range(const struct agxw_hardware_profile *profile,
                            uint64_t address, uint64_t size);
#endif
