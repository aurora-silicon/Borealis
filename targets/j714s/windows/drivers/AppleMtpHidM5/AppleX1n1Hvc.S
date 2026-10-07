/* SPDX-License-Identifier: MIT */
/*
 * x1n1 paravirt IOMMU hypercalls for a Windows EL1 guest.
 *
 * ABI (x1n1 src/sptm.c, SPTM_HVC_*): the HVC immediate selects the op,
 * x0..x5 carry the arguments and x0 returns 0 on success or ~0 on error.
 * The hypervisor captures and restores SP_EL1 around the service exit
 * (sptm_hv_capture / sptm_hv_resume); the Linux guest driver nevertheless
 * preserves SP in a scratch register across the doorbell, so the same
 * defensive pattern is kept here.  x9 is a caller-saved scratch register
 * in the Windows ARM64 ABI.
 */
.text
.p2align 2

.global AppleX1n1HvcPing
AppleX1n1HvcPing:
    mov x9, sp
    hvc #0xa510
    mov sp, x9
    ret

/* x0 = dart id */
.global AppleX1n1HvcDartInit
AppleX1n1HvcDartInit:
    mov x9, sp
    hvc #0xa511
    mov sp, x9
    ret

/* x0 = dart id, x1 = sid, x2 = iova, x3 = level */
.global AppleX1n1HvcDartAttach
AppleX1n1HvcDartAttach:
    mov x9, sp
    hvc #0xa512
    mov sp, x9
    ret

/* x0 = dart id, x1 = sid, x2 = iova, x3 = guest ipa, x4 = size, x5 = prot */
.global AppleX1n1HvcDartMap
AppleX1n1HvcDartMap:
    mov x9, sp
    hvc #0xa513
    mov sp, x9
    ret

/* x0 = dart id, x1 = sid, x2 = iova, x3 = size */
.global AppleX1n1HvcDartUnmap
AppleX1n1HvcDartUnmap:
    mov x9, sp
    hvc #0xa514
    mov sp, x9
    ret

/* x0 = dart id, x1 = sid, x2 = enable (0/1) */
.global AppleX1n1HvcDartEnable
AppleX1n1HvcDartEnable:
    mov x9, sp
    hvc #0xa515
    mov sp, x9
    ret

.global AppleX1n1HvcDartFlush
AppleX1n1HvcDartFlush:
    mov x9, sp
    hvc #0xa516
    mov sp, x9
    ret
