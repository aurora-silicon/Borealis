/* SPDX-License-Identifier: MIT */
/* x1n1/SPTM native AIC event transport, version 1. */
.text
.p2align 2
.globl NtasiSptmAicEnable
NtasiSptmAicEnable:
    hvc #0xa51a
    ret
.globl NtasiSptmAicEvent
NtasiSptmAicEvent:
    hvc #0xa51b
    ret
