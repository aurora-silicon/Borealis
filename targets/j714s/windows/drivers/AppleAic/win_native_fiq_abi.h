/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Shared x1n1 <-> Windows-FIQ-HAL arming ABI for the native-FIQ profile.
 *
 * SMC is not trappable under SPTM (WINDOWS_HANDOFF.md: "SMC cannot be trapped";
 * PSCI/SMCCC therefore use the HVC conduit), so the arming handshake that
 * m1n1-aurora performs over an SMC (HV_TIMER_FIQ_HAL_READY_MAGIC, hv_exc.c) is
 * carried over dedicated x1n1 HVC immediates instead. These values live beside
 * the existing SPTM_HVC_* block (sptm.c: SPTM_HVC_BASE 0xA510 .. LAST 0xA51F);
 * the DART range is 0xA511..0xA516, so the FIQ arming ops take 0xA517/0xA518,
 * still inside the reserved [BASE,LAST] window that sptm_hv_handle_guest_sync
 * already routes.
 *
 * This header is the single source of truth for both sides. Keep the numbers in
 * x1n1/src/sptm.c (see native-fiq/x1n1-native-fiq.patch) identical to these.
 */
#ifndef WIN_NATIVE_FIQ_ABI_H
#define WIN_NATIVE_FIQ_ABI_H

/* HVC immediates (imm16 of `hvc #imm`). Inside the SPTM_HVC reserved window. */
#define WIN_FIQ_HVC_QUERY_SLOT 0xA517u /* -> x0 = guest VA of callback QWORD, or 0 */
#define WIN_FIQ_HVC_ARM        0xA518u /* x0 = magic in; x0 = status out          */

/* Magic passed in x0 to WIN_FIQ_HVC_ARM. Same "FIQH" value m1n1-aurora uses for
 * the equivalent SMC (hv_exc.c HV_TIMER_FIQ_HAL_READY_MAGIC = 0x46514948). */
#define WIN_FIQ_ARM_MAGIC 0x46514948u /* 'F','I','Q','H' */

/*
 * Status returned in x0 from WIN_FIQ_HVC_ARM. 0 == this CPU is now armed for
 * native FIQ delivery (VM_TMR_FIQ_ENA on, patch verified, callback slot
 * non-NULL). Non-zero mirrors the refusal reason so the driver fails closed and
 * leaves the guest on the software-doorbell fallback. Values overlap the
 * hv_windows_patch_status enum where they mean the same thing.
 */
#define WIN_FIQ_ARM_OK              0u /* armed                                  */
#define WIN_FIQ_ARM_ERR_NOT_APPLIED 1u /* KiFIQException patch not APPLIED       */
#define WIN_FIQ_ARM_ERR_NO_SLOT     2u /* callback slot is 0 (patch/config)      */
#define WIN_FIQ_ARM_ERR_BAD_MAGIC   3u /* x0 != WIN_FIQ_ARM_MAGIC                */
#define WIN_FIQ_ARM_ERR_STATE       4u /* not in the Windows native-AIC phase    */

#endif /* WIN_NATIVE_FIQ_ABI_H */
