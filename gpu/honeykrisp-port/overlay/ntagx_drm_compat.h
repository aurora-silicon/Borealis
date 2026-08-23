/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTAGX_DRM_COMPAT_H
#define NTAGX_DRM_COMPAT_H

/*
 * x86_64 cross-build note (honeykrisp-port/BUILD-STATUS.md "x86_64 target"):
 * this header is force-included into EVERY C/C++ TU via the shared
 * `-Dc_args`/`-Dcpp_args -include` mechanism (see the Reproducing recipes),
 * and on x86_64 that command line also compiles Mesa's hand-written blake3
 * SIMD kernels (blake3_sse41_x86-64_windows_gnu.S etc. -- files that don't
 * exist for aarch64, which only ever builds the portable C blake3
 * reference). clang's cpp preprocesses `.S` files too, so without this
 * guard this header's C struct/typedef bodies get force-included into GAS
 * assembly and are parsed as instructions ("invalid instruction mnemonic
 * '__u32'" etc.) -- a real x86_64-only failure, VERIFIED reproduced and
 * fixed here. `__ASSEMBLER__` is the standard cpp macro both gcc and clang
 * predefine while preprocessing assembly-with-cpp sources (VERIFIED via
 * `clang -dM -E -x assembler-with-cpp`); guarding the whole body on it is a
 * no-op for every C/C++ TU on both architectures (aarch64 included) and
 * only changes behavior for `.S` files, which never needed any symbol from
 * this header anyway.
 */
#ifndef __ASSEMBLER__

/*
 * honeykrisp-h1-execution.md SS5.3: the drm.h compat shim.
 *
 * PROBLEM (VERIFIED): asahi_drm.h:10 does `#include "drm.h"`; the mesa
 * worktree's own include/drm-uapi/drm.h non-Linux (BSD/GNU) branch requires
 * <sys/ioctl.h> (__GNU__) or <sys/ioccom.h> (everything else, drm.h:48-52) --
 * neither exists on Windows. This header stands in for that branch entirely:
 * it is never itself #include_next'd (unlike the asahi_drm.h shadow next to
 * this file), it just supplies every symbol the real, unmodified
 * asahi_drm.h and this port's other Windows-reachable C files need from
 * "drm.h", derived from public facts (drm.h's own typedefs/macros, cited
 * below) plus this project's ALREADY-PINNED kmd_uapi.h primitives -- never
 * re-implemented from scratch, so there is exactly one place the Linux
 * ioctl-number bit-math lives.
 *
 * Two ways Mesa code reaches this file, both landing on identical content:
 *   1. asahi_drm.h:10's bare `#include "drm.h"` -- guard-skipped (see the
 *      asahi_drm.h shadow's header comment): once this file has defined
 *      `_DRM_H_`, the REAL drm.h (found via quoted-include search rooted at
 *      asahi_drm.h's own directory) opens and immediately no-ops out on its
 *      own `#ifndef _DRM_H_` guard (drm.h:35-36, VERIFIED). This file is
 *      the thing that actually ran.
 *   2. Any other file's `#include "drm-uapi/drm.h"` (WITH the prefix,
 *      e.g. vk_drm_syncobj.c:29, hk_queue.c post-SS2.2-D4) -- resolves to
 *      the sibling `drm-uapi/drm.h` shadow in this overlay, which just
 *      `#include`s this file directly.
 *
 * GPL notice: nothing here reads, copies, or translates Linux kernel
 * source. Every symbol below mirrors either (a) drm.h's own MIT-licensed
 * uapi text (struct shapes, flag values, cited per-symbol below) or (b)
 * this project's own already-pinned kmd_uapi.h (Linux ioctl-number bit
 * layout, cited kmd_uapi.h:113-141).
 */

#include <stdint.h>
#include <stddef.h>

/* Suppresses drm.h's own include-guard body (guard VERIFIED drm.h:35-36),
 * so a real drm.h reached via #include "drm.h" (either directly, or via
 * asahi_drm.h:10) becomes a no-op once this header has already run. */
#define _DRM_H_

/* drm.h's own non-Linux (BSD/GNU) branch typedefs, reproduced verbatim
 * (VERIFIED drm.h:53-62) rather than reached via #include, since that
 * branch itself requires headers that don't exist on Windows (see the
 * PROBLEM note above). __kernel_size_t/drm_handle_t definitions match the
 * non-Linux branch exactly (drm.h:61-62), not the Linux branch's
 * `unsigned int drm_handle_t` (drm.h:42) -- this port is never the Linux
 * branch. */
typedef int8_t   __s8;
typedef uint8_t  __u8;
typedef int16_t  __s16;
typedef uint16_t __u16;
typedef int32_t  __s32;
typedef uint32_t __u32;
typedef int64_t  __s64;
typedef uint64_t __u64;
typedef size_t   __kernel_size_t;
typedef unsigned long drm_handle_t;

/* -------------------------------------------------------------------------
 * _IOC bit layout: NRBITS 8 / TYPEBITS 8 / SIZEBITS 14 / DIRBITS 2, the
 * standard Linux ioctl-number encoding (include/uapi/asm-generic/ioctl.h --
 * not vendored in the mesa worktree, same "not a file:line MIT citation"
 * status kmd_uapi.h's own header comment explains for the identical
 * primitives it defines). Re-expressed here purely in terms of
 * kmd_uapi.h's ALREADY-PINNED NTASI_KMD_UAPI_IOC and NTASI_KMD_UAPI_IOCTL_DIR_
 * primitives (kmd_uapi.h:113-148), so the two can never independently drift
 * -- there is exactly one bit-math implementation, just two sets of
 * spellings over it (the project's own NTASI_ names, and the Linux _IOC /
 * DRM_IO names real Mesa/DRM uapi source expects to find).
 * ------------------------------------------------------------------------- */
#include "kmd_uapi.h" /* NTASI_KMD_UAPI_IOC, NTASI_KMD_UAPI_IOCTL_DIR_*, DRM_IOCTL_BASE/COMMAND_BASE */

#define _IOC_NONE  ((unsigned int)NTASI_KMD_UAPI_IOCTL_DIR_NONE)
#define _IOC_WRITE ((unsigned int)NTASI_KMD_UAPI_IOCTL_DIR_WRITE)
#define _IOC_READ  ((unsigned int)NTASI_KMD_UAPI_IOCTL_DIR_READ)

#define _IOC(dir, type, nr, size) NTASI_KMD_UAPI_IOC((dir), (type), (nr), (size))

#define _IO(type, nr)       _IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type, nr, sz)  _IOC(_IOC_READ, (type), (nr), (uint32_t)sizeof(sz))
#define _IOW(type, nr, sz)  _IOC(_IOC_WRITE, (type), (nr), (uint32_t)sizeof(sz))
#define _IOWR(type, nr, sz) _IOC(_IOC_READ | _IOC_WRITE, (type), (nr), (uint32_t)sizeof(sz))

/* drm.h:1035-1039,1297 (as pinned kmd_uapi.h:89-99,132-134). */
#define DRM_IOCTL_BASE   NTASI_KMD_UAPI_DRM_IOCTL_BASE
#define DRM_COMMAND_BASE NTASI_KMD_UAPI_DRM_COMMAND_BASE
#define DRM_IO(nr)          _IO(DRM_IOCTL_BASE, (nr))
#define DRM_IOR(nr, type)   _IOR(DRM_IOCTL_BASE, (nr), type)
#define DRM_IOW(nr, type)   _IOW(DRM_IOCTL_BASE, (nr), type)
#define DRM_IOWR(nr, type)  _IOWR(DRM_IOCTL_BASE, (nr), type)

/* -------------------------------------------------------------------------
 * Syncobj constants and struct shapes (drm.h:894-999, MIT). Only the
 * constants are strictly required to compile Mesa's vk_drm_syncobj.c
 * (VERIFIED: it references DRM_SYNCOBJ_* flags but never the raw structs
 * directly by name outside of calling libdrm's drmSyncobj* wrappers, which
 * this Windows port never links); the structs are included anyway so
 * u_sync_provider_ntagx.c (a later H1 step, out of this file's scope) can
 * `_Static_assert` them byte-identical to kmd_uapi.h's own
 * `ntasi_kmd_uapi_syncobj_*` mirrors, the same cross-check discipline as
 * every other struct in this project.
 * ------------------------------------------------------------------------- */
/* drm.h:896 */
#define DRM_SYNCOBJ_CREATE_SIGNALED (1 << 0)
/* drm.h:924-927 (WAIT_AVAILABLE used by vk_drm_syncobj.c:339, VERIFIED). */
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL (1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (1 << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE (1 << 2)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE (1 << 3)
/* drm.h:994 */
#define DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED (1 << 0)

/* struct drm_syncobj_create/destroy/array/timeline_array/wait/
 * timeline_wait/transfer (drm.h:894-999). Field-for-field copies (not an
 * #include of drm.h), same field order/types as upstream. */
struct drm_syncobj_create {
    __u32 handle;
    __u32 flags;
};

struct drm_syncobj_destroy {
    __u32 handle;
    __u32 pad;
};

struct drm_syncobj_transfer {
    __u32 src_handle;
    __u32 dst_handle;
    __u64 src_point;
    __u64 dst_point;
    __u32 flags;
    __u32 pad;
};

struct drm_syncobj_wait {
    __u64 handles;
    __s64 timeout_nsec; /* absolute, drm.h:930-931 */
    __u32 count_handles;
    __u32 flags;
    __u32 first_signaled; /* only valid when not waiting all, drm.h:934 */
    __u32 pad;
    __u64 deadline_nsec;
};

struct drm_syncobj_timeline_wait {
    __u64 handles;
    __u64 points;
    __s64 timeout_nsec; /* absolute, drm.h:950-951 */
    __u32 count_handles;
    __u32 flags;
    __u32 first_signaled;
    __u32 pad;
    __u64 deadline_nsec;
};

struct drm_syncobj_array {
    __u64 handles;
    __u32 count_handles;
    __u32 pad;
};

struct drm_syncobj_timeline_array {
    __u64 handles;
    __u64 points;
    __u32 count_handles;
    __u32 flags;
};

/* DRM_IOCTL_SYNCOBJ_* (drm.h:1219-1235). Not needed to compile Mesa on
 * Windows (nothing calls ioctl(2)/DeviceIoControl through these names --
 * util_sync_provider_ntagx.c uses kmd_uapi.h's own
 * NTASI_KMD_UAPI_IOCTL_SYNCOBJ_* instead); provided so a syntax-check TU can
 * cross-check the two independently-computed literals agree (see
 * overlay_smoke_test.c). */
#define DRM_IOCTL_SYNCOBJ_CREATE  DRM_IOWR(0xBF, struct drm_syncobj_create)
#define DRM_IOCTL_SYNCOBJ_DESTROY DRM_IOWR(0xC0, struct drm_syncobj_destroy)
#define DRM_IOCTL_SYNCOBJ_WAIT    DRM_IOWR(0xC3, struct drm_syncobj_wait)
#define DRM_IOCTL_SYNCOBJ_RESET   DRM_IOWR(0xC4, struct drm_syncobj_array)
#define DRM_IOCTL_SYNCOBJ_SIGNAL  DRM_IOWR(0xC5, struct drm_syncobj_array)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT   DRM_IOWR(0xCA, struct drm_syncobj_timeline_wait)
#define DRM_IOCTL_SYNCOBJ_QUERY           DRM_IOWR(0xCB, struct drm_syncobj_timeline_array)
#define DRM_IOCTL_SYNCOBJ_TRANSFER        DRM_IOWR(0xCC, struct drm_syncobj_transfer)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL DRM_IOWR(0xCD, struct drm_syncobj_timeline_array)

/*
 * Explicitly NOT in this shim (honeykrisp-h1-execution.md SS5.3, "Explicitly
 * not in the shim"):
 *   - xf86drm.h: every #include of it in Mesa source is guarded out on
 *     Windows (honeykrisp-h1-execution.md SS2, HAVE_LIBDRM/_WIN32 guards);
 *     nothing here needs drmSyncobj*()/drmIoctl() declarations.
 *   - struct drm_gem_close / DRM_IOCTL_GEM_CLOSE: the GEM_CLOSE path is the
 *     widened `bo_free` op (agx_device_ops_t), reached only through
 *     kmd_uapi.h's own NTASI_KMD_UAPI_IOCTL_GEM_CLOSE constant on Windows;
 *     the real DRM_IOCTL_GEM_CLOSE (drm.h:598-601,1063) is referenced only
 *     inside `#ifdef HAVE_LIBDRM` code, unreachable here.
 *   - dma-buf ioctls (DMA_BUF_IOCTL_IMPORT/EXPORT_SYNC_FILE): only reached
 *     from `#ifdef HAVE_LIBDRM` bodies (agx_bo_make_shared and friends);
 *     the externally-facing extensions that would reach them are compiled
 *     out on Windows (honeykrisp-h1-execution.md SS2.2 row P2).
 *   - struct drm_syncobj_handle / DRM_IOCTL_SYNCOBJ_{HANDLE_TO_FD,
 *     FD_TO_HANDLE}: the corresponding util_sync_provider_ntagx.c ops are
 *     hard stubs returning -EINVAL (fd export/import is Linux-only, and the
 *     extensions that would exercise them are compiled out per P2 above),
 *     so no ioctl id (11-22) was ever minted for them (kmd_uapi.h's
 *     `enum ntasi_kmd_uapi_ext_ioctl_id` only covers the 9 syncobj ops this
 *     port actually issues).
 */

#endif /* __ASSEMBLER__ */

#endif /* NTAGX_DRM_COMPAT_H */
