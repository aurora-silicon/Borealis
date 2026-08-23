/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_DISPATCH_H
#define AGXKMD_DISPATCH_H

/*
 * agxkmd.sys portable dispatch-id decode: the KMD-side inverse of
 * kmd-uapi-core's ntasi_kmd_uapi_cmd_to_ctl().
 *
 * cmd_to_ctl() runs in USER MODE (the winsys backend, agx_device_win.c per
 * drivers/AppleAgxGpu/README.md SS5.4): it takes a pinned
 * Linux-shaped drm_cmd literal and produces the Windows IO control code the
 * UMD passes to DeviceIoControl(). The KMD's IRP_MJ_DEVICE_CONTROL handler
 * (../driver/ioctl.c) sits on the OTHER side of that call: WDF hands it the
 * raw IoControlCode ULONG from the request, and it needs to recover which
 * of the 23 ntasi ioctl ids (0..22) that is, to select a handler and the
 * expected buffer sizes. That is the one direction kmd-uapi-core does not
 * provide a function for (its cmd_to_ctl is drm_cmd -> ctl, not ctl -> id),
 * so this small seam-of-a-seam fills the gap using ONLY
 * NTASI_KMD_UAPI_CTL() (kmd_uapi.h's own macro) as the single source of
 * truth for the bit layout -- no bit math is re-derived here.
 *
 * Pure C11, no WDK. This is exactly the kind of "dispatch table" logic the
 * task calls out as testable without hardware -- ../driver/ioctl.c is a
 * thin wrapper that calls agxkmd_ioctl_id_from_ctl() then switches on the
 * result.
 */

#include <stdbool.h>
#include <stdint.h>

#include "../../cores/kmd-uapi-core/kmd_uapi.h"

/* Total number of recognized ntasi ioctl ids: PART 1 (0..10, 11 ids) +
 * PART 2 (11..22, 12 ids) == 23, matching
 * NTASI_KMD_UAPI_EXT_IOCTL_ID_FIRST + NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT. */
#define AGXKMD_IOCTL_ID_COUNT \
    (NTASI_KMD_UAPI_EXT_IOCTL_ID_FIRST + NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT)

/*
 * Recovers the ntasi ioctl id (0..AGXKMD_IOCTL_ID_COUNT-1) that would
 * produce `ctl` via NTASI_KMD_UAPI_CTL(id), by trying every id in range and
 * comparing -- correct by construction against the macro, at the cost of a
 * (tiny, fixed, <=23-iteration) linear scan instead of the inverse
 * arithmetic, deliberately: a hand-derived inverse of the CTL_CODE packing
 * would be a second place that bit layout could drift from
 * NTASI_KMD_UAPI_CTL()'s definition. Returns 0 and writes *out_id on a
 * match; returns -1 (ID unchanged) for any `ctl` that is not exactly one of
 * the 23 values this driver issues -- WDF should fail such a request with
 * STATUS_INVALID_DEVICE_REQUEST (see ../driver/ioctl.c).
 */
int agxkmd_ioctl_id_from_ctl(uint32_t ctl, uint32_t *out_id);

/*
 * Once firmware recovery has failed, existing BOs and object records remain
 * ordinary driver-owned host objects: clients must still be able to read
 * back/map them and tear them down after device loss.  New work, allocation,
 * synchronization and mutation remain refused.  Keeping this classification
 * in the portable seam makes the fail-closed boundary exhaustive and
 * host-testable instead of duplicating an ad-hoc allowlist in WDF dispatch.
 */
bool agxkmd_ioctl_allowed_after_device_loss(uint32_t id);

#endif /* AGXKMD_DISPATCH_H */
