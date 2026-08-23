/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT — Windows overlay */
/*
 * Shadow of MESA/include/drm-uapi/asahi_drm.h (honeykrisp-h1-execution.md
 * SS5.3). Put this overlay directory on the include path BEFORE the mesa
 * worktree's `include/` so `#include "drm-uapi/asahi_drm.h"` (quoted, as
 * used throughout src/asahi (e.g. agx_device.h:8, VERIFIED) resolves here
 * first.
 *
 * ntagx_drm_compat.h defines `_DRM_H_` (drm.h's own include guard,
 * VERIFIED drm.h:35-36) before anything else runs, so when the REAL,
 * unmodified upstream asahi_drm.h (pulled in by #include_next below) does
 * its own `#include "drm.h"` (asahi_drm.h:10, VERIFIED), that include
 * resolves to a real drm.h somewhere on the path (its guard already
 * satisfied) and becomes a no-op. The real asahi_drm.h's struct/enum bodies
 * then compile against the compat shim's u8 through u64 / drm_handle_t
 * typedefs and DRM_IO / DRM_IOR / DRM_IOW / DRM_IOWR macros instead of
 * Linux's real ones.
 *
 * This file is 100% mechanical -- it carries no asahi-specific knowledge of
 * its own; every real fact (struct shapes, the 11 ioctl IDs, DRM_IOCTL_BASE,
 * etc.) still comes from the genuine upstream header via #include_next.
 */
#include "ntagx_drm_compat.h" /* defines _DRM_H_ first */
#include_next "drm-uapi/asahi_drm.h" /* the real MIT header, unmodified */
