/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * honeykrisp-h1-execution.md Step 2 VERIFY: cross-syntax-check the overlay.
 *
 * Compiles the REAL, unmodified upstream include/drm-uapi/asahi_drm.h (from
 * the pinned mesa worktree, reached via #include_next through this dir's
 * drm-uapi/asahi_drm.h shadow) against the Windows compat shim
 * (ntagx_drm_compat.h), then cross-checks the resulting DRM_IOCTL_ASAHI_*
 * values two independent ways:
 *
 *   1. against the SAME 11 pinned literals src/kmd-uapi-core/kmd_uapi.h
 *      itself _Static_assert's (kmd_uapi.h:558-568) -- so "the shim
 *      reproduces the real header's own ioctl numbers" is a compile-time
 *      fact, not just "the shim parses";
 *   2. two of the shim's own DRM_IOCTL_SYNCOBJ_* macros (computed via the
 *      shim's DRM_IOWR->_IOWR->_IOC chain) against kmd_uapi.h's
 *      independently-computed NTASI_KMD_UAPI_IOCTL_SYNCOBJ_* (computed
 *      directly via NTASI_KMD_UAPI_IOC) -- two different code paths over
 *      the same real drm.h nr/struct-size facts, so agreement is not a
 *      tautology.
 *
 * Suggested invocation (see this task's report for what actually ran on
 * this host and why):
 *
 *   clang -std=c11 -Wpedantic -Werror --target=aarch64-w64-mingw32 \
 *     -I <this-dir> \
 *     -I <repo>/src/kmd-uapi-core \
 *     -I <mesa-worktree>/include \
 *     -fsyntax-only overlay_smoke_test.c
 */
#include "drm-uapi/asahi_drm.h"

_Static_assert(DRM_IOCTL_ASAHI_GET_PARAMS == 0x40186440u, "overlay: DRM_IOCTL_ASAHI_GET_PARAMS");
_Static_assert(DRM_IOCTL_ASAHI_GET_TIME == 0xC0106441u, "overlay: DRM_IOCTL_ASAHI_GET_TIME");
_Static_assert(DRM_IOCTL_ASAHI_VM_CREATE == 0xC0186442u, "overlay: DRM_IOCTL_ASAHI_VM_CREATE");
_Static_assert(DRM_IOCTL_ASAHI_VM_DESTROY == 0x40086443u, "overlay: DRM_IOCTL_ASAHI_VM_DESTROY");
_Static_assert(DRM_IOCTL_ASAHI_VM_BIND == 0x40186444u, "overlay: DRM_IOCTL_ASAHI_VM_BIND");
_Static_assert(DRM_IOCTL_ASAHI_GEM_CREATE == 0xC0186445u, "overlay: DRM_IOCTL_ASAHI_GEM_CREATE");
_Static_assert(DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET == 0xC0106446u, "overlay: DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET");
_Static_assert(DRM_IOCTL_ASAHI_GEM_BIND_OBJECT == 0xC0286447u, "overlay: DRM_IOCTL_ASAHI_GEM_BIND_OBJECT");
_Static_assert(DRM_IOCTL_ASAHI_QUEUE_CREATE == 0xC0186448u, "overlay: DRM_IOCTL_ASAHI_QUEUE_CREATE");
_Static_assert(DRM_IOCTL_ASAHI_QUEUE_DESTROY == 0x40086449u, "overlay: DRM_IOCTL_ASAHI_QUEUE_DESTROY");
_Static_assert(DRM_IOCTL_ASAHI_SUBMIT == 0x4028644au, "overlay: DRM_IOCTL_ASAHI_SUBMIT");

#include "kmd_uapi.h"
_Static_assert(DRM_IOCTL_SYNCOBJ_CREATE == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE,
               "overlay DRM_IOCTL_SYNCOBJ_CREATE == kmd_uapi.h NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE");
_Static_assert(DRM_IOCTL_SYNCOBJ_TRANSFER == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER,
               "overlay DRM_IOCTL_SYNCOBJ_TRANSFER == kmd_uapi.h NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER");
_Static_assert(DRM_IOCTL_SYNCOBJ_QUERY == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY,
               "overlay DRM_IOCTL_SYNCOBJ_QUERY == kmd_uapi.h NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY");

/* Not called; just proves the TU is otherwise a normal translation unit. */
int ntagx_overlay_smoke_unused(void);
int ntagx_overlay_smoke_unused(void) { return 0; }
