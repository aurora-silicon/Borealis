;
; HalExtNativeFiqStub.asm -- hvc #imm wrappers for the native-FIQ arming ABI.
;
; SPDX-License-Identifier: MIT
;
; `hvc` has no MSVC ARM64 intrinsic, so the two arming-conduit calls are written
; by hand here. The immediates and magic MUST stay identical to
; drivers/AppleAic/win_native_fiq_abi.h and the x1n1 side (feat/native-fiq
; 8b8d5d4):
;
;   WIN_FIQ_HVC_QUERY_SLOT 0xA517  -> x0 = guest VA of the KiFIQException
;                                     callback QWORD (already installed by the
;                                     EBS patch), or 0 if unavailable.
;   WIN_FIQ_HVC_ARM        0xA518  -> x0 = magic in (WIN_FIQ_ARM_MAGIC 'FIQH'
;                                     0x46514948); x0 = WIN_FIQ_ARM_* status out.
;
; Both immediates sit inside x1n1's reserved SPTM_HVC window [0xA510,0xA51F] and
; are handled inline by sptm_hv_win_fiq_hvc() with no SPTM exit. Under SPTM/x1n1
; `hvc` traps to EL2 with GPRs intact, so x0 carries the argument in and the
; result out; these wrappers add only the branch-and-return.
;
; Assembled only for the native-FIQ profile: when NTASI_ENABLE_NATIVE_FIQ is not
; predefined for the assembler the body is empty, so the default extension is
; byte-unchanged. The native-FIQ build predefines it, e.g. armasm64
;   --predefine "NTASI_ENABLE_NATIVE_FIQ SETL {TRUE}"
;

    IF :DEF: NTASI_ENABLE_NATIVE_FIQ

    AREA    |.text$mn|, CODE, READONLY

    EXPORT  NtasiHvcQuerySlot
    EXPORT  NtasiHvcArm

; ULONGLONG NtasiHvcQuerySlot(void)
NtasiHvcQuerySlot PROC
    hvc     #0xA517
    ret
    ENDP

; ULONG NtasiHvcArm(ULONG Magic)   ; Magic already in w0/x0 per AAPCS64
NtasiHvcArm PROC
    hvc     #0xA518
    ret
    ENDP

    ENDIF

    END
