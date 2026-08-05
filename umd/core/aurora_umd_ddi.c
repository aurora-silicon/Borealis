/* SPDX-License-Identifier: MIT
 *
 * Portable DDI interface-version negotiation.  See aurora_umd_ddi.h for the
 * provenance of every constant.
 */

#include "aurora_umd_ddi.h"

struct aurora_umd_iface_entry {
    uint32_t                          iface;
    uint32_t                          build;
    enum aurora_umd_devicefuncs_kind  kind;
    enum aurora_umd_feature_level     ceiling;
};

/* Newest first.  pfnGetSupportedVersions is documented to report the set the
 * driver supports; the runtime picks one and passes it back through
 * CreateDevice, so this table is the single source of truth for both. */
static const struct aurora_umd_iface_entry kIfaces[] = {
    { AURORA_UMD_IFACE_D3D11_0_7, AURORA_UMD_BUILD_D3D11_0,
      AURORA_UMD_DEVICEFUNCS_D3D11,   AURORA_UMD_FL_11_0 },
    { AURORA_UMD_IFACE_D3D11_0,   AURORA_UMD_BUILD_D3D11_0,
      AURORA_UMD_DEVICEFUNCS_D3D11,   AURORA_UMD_FL_11_0 },
    { AURORA_UMD_IFACE_D3D10_1_7, 0u,
      AURORA_UMD_DEVICEFUNCS_D3D10_1, AURORA_UMD_FL_10_1 },
    { AURORA_UMD_IFACE_D3D10_1_X, 0u,
      AURORA_UMD_DEVICEFUNCS_D3D10_1, AURORA_UMD_FL_10_1 },
    { AURORA_UMD_IFACE_D3D10_1,   1u,
      AURORA_UMD_DEVICEFUNCS_D3D10_1, AURORA_UMD_FL_10_1 },
    { AURORA_UMD_IFACE_D3D10_0_7, 0u,
      AURORA_UMD_DEVICEFUNCS_D3D10,   AURORA_UMD_FL_10_0 },
    { AURORA_UMD_IFACE_D3D10_0_X, 0u,
      AURORA_UMD_DEVICEFUNCS_D3D10,   AURORA_UMD_FL_10_0 },
    { AURORA_UMD_IFACE_D3D10_0,   4u,
      AURORA_UMD_DEVICEFUNCS_D3D10,   AURORA_UMD_FL_10_0 }
};

#define AURORA_UMD_IFACE_COUNT \
    (sizeof kIfaces / sizeof kIfaces[0])

/* D3D11_1 is intentionally absent above.  Advertising it obliges the driver to
 * fill D3D11_1DDI_DEVICEFUNCS (MEASURED 1240 B / 155 slots on ARM64) and to
 * implement the WDDM 1.2 tiled-resource and logic-op DDIs; none of that is
 * written yet, and a driver that advertises an interface it cannot fill
 * corrupts the runtime's table rather than failing cleanly. */

static const struct aurora_umd_iface_entry *
aurora_umd_lookup(uint32_t iface)
{
    size_t i;

    for (i = 0; i < AURORA_UMD_IFACE_COUNT; ++i) {
        if (kIfaces[i].iface == iface)
            return &kIfaces[i];
    }
    return NULL;
}

/* Advertised iff this build fills the table that interface implies.  Feature
 * level does not enter into it -- see the header for why the two are separate.
 */
static bool
aurora_umd_entry_advertised(const struct aurora_umd_iface_entry *entry)
{
    if (entry == NULL)
        return false;

    if (entry->kind == AURORA_UMD_DEVICEFUNCS_D3D11)
        return AURORA_UMD_DDI_ADVERTISE_D3D11 != 0;

    /* The D3D10 and D3D10.1 tables are recognised but never filled by this
     * build.  Mesa's d3d10umd fills exactly those two and not D3D11
     * (src/gallium/frontends/d3d10umd/State.h:39-40 sets SUPPORT_D3D10_1 and
     * SUPPORT_D3D11 to 0, and Device.cpp:112-126 has no D3D11 case at all);
     * Aurora is the mirror image of that, which is why the two can eventually
     * be composed rather than duplicated. */
    return false;
}

bool
aurora_umd_ddi_iface_accepted(uint32_t iface)
{
    return aurora_umd_entry_advertised(aurora_umd_lookup(iface));
}

enum aurora_umd_devicefuncs_kind
aurora_umd_ddi_devicefuncs_kind(uint32_t iface)
{
    const struct aurora_umd_iface_entry *entry = aurora_umd_lookup(iface);

    if (entry == NULL)
        return AURORA_UMD_DEVICEFUNCS_NONE;
    return entry->kind;
}

enum aurora_umd_feature_level
aurora_umd_ddi_feature_level(uint32_t iface)
{
    const struct aurora_umd_iface_entry *entry = aurora_umd_lookup(iface);

    if (!aurora_umd_entry_advertised(entry))
        return AURORA_UMD_FL_NONE;
    if ((unsigned)entry->ceiling > (unsigned)AURORA_UMD_MAX_FEATURE_LEVEL)
        return (enum aurora_umd_feature_level)AURORA_UMD_MAX_FEATURE_LEVEL;
    return entry->ceiling;
}

size_t
aurora_umd_ddi_supported_list(uint64_t *out, size_t cap)
{
    size_t i;
    size_t n = 0;

    if (out == NULL)
        return 0;

    for (i = 0; i < AURORA_UMD_IFACE_COUNT; ++i) {
        if (!aurora_umd_entry_advertised(&kIfaces[i]))
            continue;
        if (n >= cap)
            return 0; /* fail closed: never report a truncated set */
        out[n++] = AURORA_UMD_DDI_SUPPORTED(kIfaces[i].iface, kIfaces[i].build);
    }

    return n;
}

uint32_t
aurora_umd_ddi_supported_iface(uint64_t supported)
{
    return (uint32_t)(supported >> 32);
}

uint32_t
aurora_umd_ddi_supported_build(uint64_t supported)
{
    return (uint32_t)((supported >> 16) & 0xffffu);
}
