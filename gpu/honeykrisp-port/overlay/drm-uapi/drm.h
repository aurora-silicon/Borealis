/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT — Windows overlay */
/*
 * Shadow of MESA/include/drm-uapi/drm.h (honeykrisp-h1-execution.md SS5.3).
 * Unlike drm-uapi/asahi_drm.h (sibling in this dir), this shadow does NOT
 * #include_next the real drm.h at all -- the compat shim alone is a
 * complete-enough substitute for every symbol this port's non-generated
 * Windows-reachable C files reference (`vk_drm_syncobj.c:29`,
 * `hk_queue.c`'s post-SS2.2-D4 `#include "drm-uapi/drm.h"`, VERIFIED).
 * Reached whenever something includes "drm-uapi/drm.h" WITH the prefix
 * (files outside include/drm-uapi/ itself); asahi_drm.h's own bare
 * `#include "drm.h"` (no prefix, quoted-relative to its own directory) is
 * handled by ntagx_drm_compat.h's `_DRM_H_` guard trick instead (see the
 * asahi_drm.h shadow's header comment) -- both paths land on the exact same
 * compat content.
 */
#include "ntagx_drm_compat.h"
