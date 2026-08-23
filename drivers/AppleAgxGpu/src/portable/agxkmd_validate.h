/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_VALIDATE_H
#define AGXKMD_VALIDATE_H

/*
 * agxkmd.sys portable ioctl-argument validation: one function per
 * kmd-uapi-core struct that carries an invariant beyond what
 * `_Static_assert(sizeof/offsetof...)` in kmd_uapi.h already guarantees
 * (field layout). This is the layer ../driver/ioctl_*.c is expected to call
 * immediately after `WdfRequestRetrieveInputBuffer` and before doing
 * anything else -- MBZ/pad fields actually zero, enum fields actually
 * in-range, cross-field relationships (kernel_start < kernel_end, stride
 * covers the fixed struct, etc.) actually hold. None of this requires a GPU,
 * firmware, or MMIO -- it is exactly the "reject malformed input before
 * touching any object table or hardware" step every real ioctl handler
 * needs, so unlike the driver-side TODO_GPU()-marked bodies, these functions
 * are REAL, complete logic, not stubs.
 *
 * Every function takes a `const struct ntasi_kmd_uapi_*` already copied out
 * of the (untrusted) request buffer at its expected size (size checking
 * itself -- InputBufferLength == sizeof(struct) -- is the dispatch table's
 * job in ../driver/ioctl.c, not this file's; see NTASI_KMD_UAPI_CTL()'s
 * in_size/out_size in kmd_uapi.h). Returns AGXKMD_OK or AGXKMD_ERR_ARGUMENT;
 * never dereferences an embedded user pointer (`pointer`/`userptr`/`syncs`/
 * `cmdbuf`/`handles`/`points` fields) -- those are opaque uint64_t VAs at
 * this layer, checked only for "is this ioctl allowed to leave it 0", never
 * probed or copied (that is ../driver/ioctl.c's user-buffer-marshalling job,
 * which itself does not require hardware but does require the WDK's
 * Probe/MmSafeCopy family -- see README.md "Memory").
 *
 * Pure C11, no WDK, no malloc. Depends only on kmd-uapi-core (struct shapes)
 * and agx-uat-core (the 16 KiB UAT page size used for alignment checks).
 */

#include "../../cores/kmd-uapi-core/kmd_uapi.h"

#include "agxkmd_objtable.h" /* enum agxkmd_status (AGXKMD_OK / AGXKMD_ERR_ARGUMENT) */

/* Skeleton-only bounds (OUR DESIGN, not part of the pinned ABI): a real KMD
 * must cap how much untrusted work one ioctl call can ask for before it
 * even starts touching object tables. asahi_drm.h does not itself define
 * a maximum num_binds / sync count / cmdbuf size; these are conservative,
 * documented skeleton limits so agxkmd_validate_* stays a total function
 * over all uint32_t/uint64_t inputs. */
#define AGXKMD_MAX_BIND_OPS_PER_CALL 4096u
#define AGXKMD_MAX_SYNCS_PER_SUBMIT 64u
#define AGXKMD_MAX_CMDBUF_BYTES (16u * 1024u * 1024u) /* 16 MiB, generous for one submit */
#define AGXKMD_VM_USER_START 0x4000ull
#define AGXKMD_VM_USER_END 0x7fffff8000ull
#define AGXKMD_VM_KERNEL_MIN_SIZE 0x20000000ull

/* PART 1: the 11 pinned asahi ioctls (kmd_uapi.h enum ntasi_kmd_uapi_ioctl_id). */

int agxkmd_validate_get_params(const struct ntasi_kmd_uapi_get_params *a);
int agxkmd_validate_get_time(const struct ntasi_kmd_uapi_get_time *a);
int agxkmd_validate_vm_create(const struct ntasi_kmd_uapi_vm_create *a);
int agxkmd_validate_vm_destroy(const struct ntasi_kmd_uapi_vm_destroy *a);
/* Validates only the fixed VM_BIND header (vm_id/num_binds/stride/pad), not
 * the num_binds x stride out-of-line array at `userptr` -- that array is
 * copied in by the driver, then each element validated one at a time via
 * agxkmd_validate_gem_bind_op() below. */
int agxkmd_validate_vm_bind_header(const struct ntasi_kmd_uapi_vm_bind *a);
int agxkmd_validate_gem_bind_op(const struct ntasi_kmd_uapi_gem_bind_op *op);
int agxkmd_validate_gem_create(const struct ntasi_kmd_uapi_gem_create *a);
int agxkmd_validate_gem_mmap_offset(const struct ntasi_kmd_uapi_gem_mmap_offset *a);
int agxkmd_validate_gem_bind_object(const struct ntasi_kmd_uapi_gem_bind_object *a);
int agxkmd_validate_queue_create(const struct ntasi_kmd_uapi_queue_create *a);
int agxkmd_validate_queue_destroy(const struct ntasi_kmd_uapi_queue_destroy *a);
/* Validates only the fixed SUBMIT header, not the cmdbuf/syncs out-of-line
 * arrays; see agxkmd_validate_cmd_header() / agxkmd_validate_sync_entry(). */
int agxkmd_validate_submit_header(const struct ntasi_kmd_uapi_submit *a);
/* One drm_asahi_cmd_header inside a flat cmdbuf: cmd_type in range and
 * `size` (the payload following this 8-byte header) fits in the bytes
 * remaining in the cmdbuf. This helper intentionally validates only one
 * isolated header; agx-cmdstream-core/agx_submit_plan performs the complete payload,
 * attachment, barrier, and cross-record validation. */
int agxkmd_validate_cmd_header(const struct ntasi_kmd_uapi_cmd_header *h,
                                uint32_t remaining_bytes);
/* One drm_asahi_sync element of SUBMIT's syncs array. */
int agxkmd_validate_sync_entry(const struct ntasi_kmd_uapi_sync *s);

/* PART 2: the 12 Windows-extension ioctls (kmd_uapi.h enum ntasi_kmd_uapi_ext_ioctl_id). */

int agxkmd_validate_syncobj_create(const struct ntasi_kmd_uapi_syncobj_create *a);
int agxkmd_validate_syncobj_destroy(const struct ntasi_kmd_uapi_syncobj_destroy *a);
int agxkmd_validate_syncobj_array(const struct ntasi_kmd_uapi_syncobj_array *a);
int agxkmd_validate_syncobj_wait(const struct ntasi_kmd_uapi_syncobj_wait *a);
int agxkmd_validate_syncobj_timeline_wait(const struct ntasi_kmd_uapi_syncobj_timeline_wait *a);
int agxkmd_validate_syncobj_timeline_array(const struct ntasi_kmd_uapi_syncobj_timeline_array *a,
                                            bool is_query);
int agxkmd_validate_syncobj_transfer(const struct ntasi_kmd_uapi_syncobj_transfer *a);
int agxkmd_validate_gem_close(const struct ntasi_kmd_uapi_gem_close *a);
int agxkmd_validate_gem_mmap(const struct ntasi_kmd_uapi_gem_mmap *a);
int agxkmd_validate_gem_munmap(const struct ntasi_kmd_uapi_gem_munmap *a);

#endif /* AGXKMD_VALIDATE_H */
