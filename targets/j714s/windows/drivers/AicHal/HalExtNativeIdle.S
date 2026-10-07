/* SPDX-License-Identifier: MIT */
/* T6050 WFI preserves SP but can clear every GPR and Q register. */
.text
.p2align 2
.globl NtasiNativeIdleWait
.seh_proc NtasiNativeIdleWait
NtasiNativeIdleWait:
 bti c
 .seh_nop
 sub sp, sp, #0x320
 .seh_stackalloc 0x320
 stp x29, x30, [sp, #0]
 .seh_save_fplr 0
 mov x29, sp
 .seh_set_fp
 stp x19, x20, [sp, #16]
 .seh_save_regp x19, 16
 stp x21, x22, [sp, #32]
 .seh_save_regp x21, 32
 stp x23, x24, [sp, #48]
 .seh_save_regp x23, 48
 stp x25, x26, [sp, #64]
 .seh_save_regp x25, 64
 stp x27, x28, [sp, #80]
 .seh_save_regp x27, 80
 str x18, [sp, #0x60]
 .seh_nop
 stp x0, x1, [sp, #112]
 .seh_nop
 stp x2, x3, [sp, #128]
 .seh_nop
 stp x4, x5, [sp, #144]
 .seh_nop
 stp x6, x7, [sp, #160]
 .seh_nop
 stp x8, x9, [sp, #176]
 .seh_nop
 stp x10, x11, [sp, #192]
 .seh_nop
 stp x12, x13, [sp, #208]
 .seh_nop
 stp x14, x15, [sp, #224]
 .seh_nop
 stp x16, x17, [sp, #240]
 .seh_nop
 mrs x0, fpcr
 .seh_nop
 mrs x1, fpsr
 .seh_nop
 stp x0, x1, [sp, #0x100]
 .seh_nop
 mrs x0, nzcv
 .seh_nop
 str x0, [sp, #0x110]
 .seh_nop
 str q0, [sp, #416]
 .seh_nop
 str q1, [sp, #432]
 .seh_nop
 str q2, [sp, #448]
 .seh_nop
 str q3, [sp, #464]
 .seh_nop
 str q4, [sp, #480]
 .seh_nop
 str q5, [sp, #496]
 .seh_nop
 str q6, [sp, #512]
 .seh_nop
 str q7, [sp, #528]
 .seh_nop
 str q8, [sp, #288]
 .seh_save_freg d8, 288
 str q9, [sp, #304]
 .seh_save_freg d9, 304
 str q10, [sp, #320]
 .seh_save_freg d10, 320
 str q11, [sp, #336]
 .seh_save_freg d11, 336
 str q12, [sp, #352]
 .seh_save_freg d12, 352
 str q13, [sp, #368]
 .seh_save_freg d13, 368
 str q14, [sp, #384]
 .seh_save_freg d14, 384
 str q15, [sp, #400]
 .seh_save_freg d15, 400
 str q16, [sp, #544]
 .seh_nop
 str q17, [sp, #560]
 .seh_nop
 str q18, [sp, #576]
 .seh_nop
 str q19, [sp, #592]
 .seh_nop
 str q20, [sp, #608]
 .seh_nop
 str q21, [sp, #624]
 .seh_nop
 str q22, [sp, #640]
 .seh_nop
 str q23, [sp, #656]
 .seh_nop
 str q24, [sp, #672]
 .seh_nop
 str q25, [sp, #688]
 .seh_nop
 str q26, [sp, #704]
 .seh_nop
 str q27, [sp, #720]
 .seh_nop
 str q28, [sp, #736]
 .seh_nop
 str q29, [sp, #752]
 .seh_nop
 str q30, [sp, #768]
 .seh_nop
 str q31, [sp, #784]
 .seh_nop
 .seh_endprologue
 bl NtasiNativeIdlePrepare
 dsb sy
 isb
 wfi
 isb
 .seh_startepilogue
 ldr q31, [sp, #784]
 .seh_nop
 ldr q30, [sp, #768]
 .seh_nop
 ldr q29, [sp, #752]
 .seh_nop
 ldr q28, [sp, #736]
 .seh_nop
 ldr q27, [sp, #720]
 .seh_nop
 ldr q26, [sp, #704]
 .seh_nop
 ldr q25, [sp, #688]
 .seh_nop
 ldr q24, [sp, #672]
 .seh_nop
 ldr q23, [sp, #656]
 .seh_nop
 ldr q22, [sp, #640]
 .seh_nop
 ldr q21, [sp, #624]
 .seh_nop
 ldr q20, [sp, #608]
 .seh_nop
 ldr q19, [sp, #592]
 .seh_nop
 ldr q18, [sp, #576]
 .seh_nop
 ldr q17, [sp, #560]
 .seh_nop
 ldr q16, [sp, #544]
 .seh_nop
 ldr q15, [sp, #400]
 .seh_save_freg d15, 400
 ldr q14, [sp, #384]
 .seh_save_freg d14, 384
 ldr q13, [sp, #368]
 .seh_save_freg d13, 368
 ldr q12, [sp, #352]
 .seh_save_freg d12, 352
 ldr q11, [sp, #336]
 .seh_save_freg d11, 336
 ldr q10, [sp, #320]
 .seh_save_freg d10, 320
 ldr q9, [sp, #304]
 .seh_save_freg d9, 304
 ldr q8, [sp, #288]
 .seh_save_freg d8, 288
 ldr q7, [sp, #528]
 .seh_nop
 ldr q6, [sp, #512]
 .seh_nop
 ldr q5, [sp, #496]
 .seh_nop
 ldr q4, [sp, #480]
 .seh_nop
 ldr q3, [sp, #464]
 .seh_nop
 ldr q2, [sp, #448]
 .seh_nop
 ldr q1, [sp, #432]
 .seh_nop
 ldr q0, [sp, #416]
 .seh_nop
 ldr x0, [sp, #0x110]
 .seh_nop
 msr nzcv, x0
 .seh_nop
 ldp x0, x1, [sp, #0x100]
 .seh_nop
 msr fpcr, x0
 .seh_nop
 msr fpsr, x1
 .seh_nop
 ldp x16, x17, [sp, #240]
 .seh_nop
 ldp x14, x15, [sp, #224]
 .seh_nop
 ldp x12, x13, [sp, #208]
 .seh_nop
 ldp x10, x11, [sp, #192]
 .seh_nop
 ldp x8, x9, [sp, #176]
 .seh_nop
 ldp x6, x7, [sp, #160]
 .seh_nop
 ldp x4, x5, [sp, #144]
 .seh_nop
 ldp x2, x3, [sp, #128]
 .seh_nop
 ldp x0, x1, [sp, #112]
 .seh_nop
 ldr x18, [sp, #0x60]
 .seh_nop
 ldp x27, x28, [sp, #80]
 .seh_save_regp x27, 80
 ldp x25, x26, [sp, #64]
 .seh_save_regp x25, 64
 ldp x23, x24, [sp, #48]
 .seh_save_regp x23, 48
 ldp x21, x22, [sp, #32]
 .seh_save_regp x21, 32
 ldp x19, x20, [sp, #16]
 .seh_save_regp x19, 16
 ldp x29, x30, [sp, #0]
 .seh_save_fplr 0
 add sp, sp, #0x320
 .seh_stackalloc 0x320
 .seh_endepilogue
 ret
.seh_endproc
