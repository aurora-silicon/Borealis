/* SPDX-License-Identifier: MIT */
.text
.global CenScanReplayEntry
CenScanReplayEntry:
    mov x0, #0x48000000
    mov sp, x0
    mov x0, #(3 << 20)
    msr cpacr_el1, x0
    isb
    // The installed WDK library uses unaligned loads. Map RAM as Normal
    // memory; MMU-off Device attributes would fault despite valid buffers.
    adr x0, ReplayL1
    msr ttbr0_el1, x0
    mov x0, #0xff00
    msr mair_el1, x0
    mov x0, #0x3519
    movk x0, #0x80, lsl #16
    msr tcr_el1, x0
    dsb sy
    tlbi vmalle1
    dsb sy
    isb
    mrs x0, sctlr_el1
    orr x0, x0, #1
    msr sctlr_el1, x0
    isb
    bl CenScanReplayMain
1:  b 1b
.global ReplaySemihost
ReplaySemihost:
    hlt #0xf000
    ret
/* The fixture is /GS-. The installed parser's check helper uses x0. No
 * production binary links these test-only fail-fast/success shims. */
.global __security_check_cookie
__security_check_cookie:
    ret
.global __chkstk
__chkstk:
    ret
.global __GSHandlerCheck
 .global __report_gsfailure
__GSHandlerCheck:
__report_gsfailure:
    b ReplayUnexpectedRuntime
.section .data
.balign 4096
ReplayL1:
    .quad 0x401
    .quad 0x40000705
    .space 4080
