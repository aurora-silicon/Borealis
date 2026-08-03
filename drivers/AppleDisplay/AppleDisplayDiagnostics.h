/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DIAGNOSTICS_H
#define ASI_APPLE_DISPLAY_DIAGNOSTICS_H

/* Host/user/kernel-shared, read-only AppleDisplay diagnostic ABI. */
#include <stdint.h>

#define APPLE_DISPLAY_DEBUG_SIGNATURE 0x5053444Au /* "JDSP" */
#define APPLE_DISPLAY_DEBUG_VERSION   2u
#define APPLE_DISPLAY_ESCAPE_SIGNATURE 0x5345444Au /* "JDES" */
#define APPLE_DISPLAY_ESCAPE_VERSION   1u
#define APPLE_DISPLAY_ESCAPE_QUERY_SNAPSHOT 1u

/* Stable, bounded state snapshot. Keep additions append-only and bump the
 * version if the interpretation of any existing field changes. */
struct apple_display_debug_snapshot {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t reason;
    uint32_t started;
    uint32_t post_display_owned;
    uint32_t dcp_present;
    uint32_t dcp_takeover_active;
    uint32_t inherited_framebuffer_ready;
    uint32_t iboot_ready;
    uint32_t panel_powered;
    uint32_t rtkit_crashed;
    uint32_t boot_stage;
    uint32_t timing_count;
    uint32_t color_count;
    uint32_t mapped_scanout_count;
    uint32_t external_scanout_active;
    uint32_t runtime_lock_acquired;
    uint64_t scanout_ownership_epoch;
    uint64_t post_framebuffer_physical;
    uint64_t inherited_framebuffer_dva;
    uint64_t dcp_dart_root_physical;
    uint64_t scanout_dart_root_physical;
    uint32_t retained_fallback_active;
    uint32_t start_source;
};

/* D3DKMT_ESCAPE_DRIVERPRIVATE request/response. The caller initializes the
 * four leading fields; the driver fills snapshot without changing them. */
struct apple_display_escape_v1 {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t operation;
    struct apple_display_debug_snapshot snapshot;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_display_debug_snapshot) == 120u,
               "JDSP ABI size changed without a version bump");
_Static_assert(sizeof(struct apple_display_escape_v1) == 136u,
               "JDES ABI size changed without a version bump");
#endif

#endif
