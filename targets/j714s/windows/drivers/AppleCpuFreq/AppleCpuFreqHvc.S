/* SPDX-License-Identifier: MIT */
.text
.p2align 2
.globl AppleCpuFreqHvc
AppleCpuFreqHvc:
    hvc #0xa521
    ret
