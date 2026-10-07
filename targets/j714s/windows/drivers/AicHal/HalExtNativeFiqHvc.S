/* SPDX-License-Identifier: MIT */
.text
.p2align 2
.global NtasiHvcQuerySlot
NtasiHvcQuerySlot:
    hvc #0xa517
    ret
.global NtasiHvcArm
NtasiHvcArm:
    hvc #0xa518
    ret
.global NtasiHvcNativeFiqDoorbell
NtasiHvcNativeFiqDoorbell:
    hvc #0xa51c
    ret
.global NtasiHvcNativeFiqDebugFlags
NtasiHvcNativeFiqDebugFlags:
    hvc #0xa51d
    ret

/* Opt-in diagnostic caller only; x0..x5 contain the first timer EOI state. */
.global NtasiHvcNativeFiqEoiProbe
NtasiHvcNativeFiqEoiProbe:
    hvc #0xa51e
    ret

.global NtasiHvcNativeIdleSlot
NtasiHvcNativeIdleSlot:
    hvc #0xa51f
    ret

/* x1 is zero for legacy HVs; new HVs return the verified profile helper. */
.global NtasiHvcNativeIdlePrepare
NtasiHvcNativeIdlePrepare:
    mov x1, #0
    hvc #0xa51f
    mov x0, x1
    ret
