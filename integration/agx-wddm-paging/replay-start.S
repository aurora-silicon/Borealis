/* SPDX-License-Identifier: MIT */
.text
.p2align 2
.globl AgxwReplayEntry
AgxwReplayEntry:
    mov x0, #0x48000000
    mov sp, x0
    bl AgxwReplayMain
1:  b 1b
