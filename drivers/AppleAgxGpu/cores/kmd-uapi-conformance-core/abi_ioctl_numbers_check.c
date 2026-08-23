/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * ABI conformance test, layer 2: IOCTL NUMBERS.
 *
 * abi_layout_check.c proves struct layout using the REAL, unshimmed Mesa
 * headers. This file proves the other half of task item 3: that the
 * numeric ioctl-number literals kmd_uapi.h pins (NTASI_KMD_UAPI_IOCTL_*)
 * agree with what a Linux <sys/ioctl.h> would actually compute for each
 * real DRM_IOCTL_ASAHI_* and DRM_IOCTL_SYNCOBJ_* from the real header.
 *
 * Why this needs a DIFFERENT include strategy than abi_layout_check.c:
 * this host is Darwin, and asahi_drm.h pulls in drm.h, whose non-Linux
 * branch uses BSD <sys/ioccom.h> for its _IOC family. BSD's direction-bit
 * VALUES differ from Linux's asm-generic/ioctl.h ones (BSD IOC_IN =
 * 0x80000000, IOC_OUT = 0x40000000; Linux _IOC_WRITE<<30 = 0x40000000,
 * _IOC_READ<<30 = 0x80000000 -- literally swapped). VERIFIED by hand during
 * this task: compiling the real header directly on this Mac produces
 * DRM_IOCTL_ASAHI_SUBMIT = 0x8028644a, not the Linux value 0x4028644a
 * kmd_uapi.h pins -- a real, reproducible difference, but an artifact of
 * which _IOC family answered the question, not an ABI bug (SUBMIT is
 * DRM_IOW: direction bits set, size/type/nr bits unchanged either way).
 *
 * So this file does NOT compile the real header standalone. It goes
 * through this project's existing Windows overlay
 * (gpu/honeykrisp-port/overlay/), which is a from-scratch, Linux-style
 * _IOC / DRM_IO* / DRM_IOCTL_BASE / DRM_COMMAND_BASE shim (built on kmd_uapi.h's
 * own already-pinned NTASI_KMD_UAPI_IOC primitive, see
 * ntagx_drm_compat.h's own header comment) that is `#include_next`d BEFORE
 * the real, unmodified asahi_drm.h -- so the real header's own anonymous
 * `enum { DRM_IOCTL_ASAHI_* = DRM_IOCTL_ASAHI(access, id, type) }`
 * (asahi_drm.h:1176-1188) expands using the SHIM's Linux-correct _IOC
 * math, the REAL DRM_ASAHI_<id> ordinal, and the REAL sizeof(struct
 * drm_asahi_<type>) -- giving the true Linux ioctl number with ZERO
 * hand-transcription of which access letter (R/W/WR) each ioctl uses (the
 * real header's own macro invocations decide that, not this file). Ditto
 * for the 9 real `DRM_IOCTL_SYNCOBJ_*` macros the shim also derives.
 *
 * This overlay is not modified by this task (read-only reuse, same as any
 * other sibling seam consumed via relative -I, e.g. src/ntagx-shim/Makefile
 * reusing kmd-uapi-core/kmd-syncobj-core) and is not re-verified here from
 * scratch: overlay/overlay_smoke_test.c already independently proves 11/11
 * PART-1 ioctls and 3/9 syncobj ioctls (kmd_uapi.h's OWN hardcoded literal
 * pins, cross-checked against DRM_IOCTL_ASAHI_* and DRM_IOCTL_SYNCOBJ_* built
 * this same way). This file extends that same cross-check to the full 20
 * mechanically-derivable ioctls (11 PART-1 + 9 syncobj) for completeness.
 *
 * GEM_CLOSE (kmd_uapi.h ext id 20) is deliberately NOT re-derived here:
 * the overlay's own header comment documents that it omits `struct
 * drm_gem_close` / `DRM_IOCTL_GEM_CLOSE` on purpose (the real GEM_CLOSE
 * call site in agx_device.c is `#ifdef HAVE_LIBDRM`-only and unreachable
 * on Windows -- ntagx_drm_compat.h's own "Explicitly NOT in this shim"
 * list). Its STRUCT layout is still fully covered (`drm_gem_close` is part
 * of abi_layout_check.c's PART 2 table, using the real struct); only its
 * ioctl-number literal (kmd_uapi.h:895, NTASI_KMD_UAPI_IOCTL_GEM_CLOSE ==
 * 0x40086409u) relies solely on kmd_uapi.h's own internal `_Static_assert`
 * against the hand-verified real facts cited there (nr=0x09, DRM_IOW,
 * drm.h:1063) rather than a second, independent re-derivation in this
 * file -- see README.md "What this does NOT prove" for why that gap is
 * accepted rather than worked around.
 *
 * GEM_MMAP / GEM_MUNMAP (ext ids 21/22): OUR DESIGN, no upstream ioctl
 * number exists to compare against at all -- not attempted here, per
 * kmd_uapi.h's own "OUR DESIGN (no real Linux nr exists)" comment.
 */

#include "drm-uapi/asahi_drm.h" /* resolves to the overlay's shadow first (-I order in the Makefile) */

#include "kmd_uapi.h" /* also reachable transitively via the shim, included directly for clarity */

#include <stdio.h>

struct ioctl_expect {
    const char *name;
    uint32_t real;    /* DRM_IOCTL_ASAHI_* / DRM_IOCTL_SYNCOBJ_*, via the real header + overlay shim */
    uint32_t pinned;  /* NTASI_KMD_UAPI_IOCTL_*, kmd_uapi.h's own hardcoded-literal-verified macro */
};

/* All 20 comparisons are _Static_assert, not runtime table entries, so a
 * mismatch fails `make` itself -- matching abi_layout_check.c's rationale.
 * The struct below exists only so main() can print a readable per-entry
 * summary; it is populated FROM the already-_Static_assert-proven-equal
 * pairs, not a second source of truth. */
_Static_assert(DRM_IOCTL_ASAHI_GET_PARAMS == NTASI_KMD_UAPI_IOCTL_GET_PARAMS, "ioctl#: GET_PARAMS");
_Static_assert(DRM_IOCTL_ASAHI_GET_TIME == NTASI_KMD_UAPI_IOCTL_GET_TIME, "ioctl#: GET_TIME");
_Static_assert(DRM_IOCTL_ASAHI_VM_CREATE == NTASI_KMD_UAPI_IOCTL_VM_CREATE, "ioctl#: VM_CREATE");
_Static_assert(DRM_IOCTL_ASAHI_VM_DESTROY == NTASI_KMD_UAPI_IOCTL_VM_DESTROY, "ioctl#: VM_DESTROY");
_Static_assert(DRM_IOCTL_ASAHI_VM_BIND == NTASI_KMD_UAPI_IOCTL_VM_BIND, "ioctl#: VM_BIND");
_Static_assert(DRM_IOCTL_ASAHI_GEM_CREATE == NTASI_KMD_UAPI_IOCTL_GEM_CREATE, "ioctl#: GEM_CREATE");
_Static_assert(DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET == NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET, "ioctl#: GEM_MMAP_OFFSET");
_Static_assert(DRM_IOCTL_ASAHI_GEM_BIND_OBJECT == NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT, "ioctl#: GEM_BIND_OBJECT");
_Static_assert(DRM_IOCTL_ASAHI_QUEUE_CREATE == NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, "ioctl#: QUEUE_CREATE");
_Static_assert(DRM_IOCTL_ASAHI_QUEUE_DESTROY == NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, "ioctl#: QUEUE_DESTROY");
_Static_assert(DRM_IOCTL_ASAHI_SUBMIT == NTASI_KMD_UAPI_IOCTL_SUBMIT, "ioctl#: SUBMIT");

_Static_assert(DRM_IOCTL_SYNCOBJ_CREATE == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, "ioctl#: SYNCOBJ_CREATE");
_Static_assert(DRM_IOCTL_SYNCOBJ_DESTROY == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY, "ioctl#: SYNCOBJ_DESTROY");
_Static_assert(DRM_IOCTL_SYNCOBJ_WAIT == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, "ioctl#: SYNCOBJ_WAIT");
_Static_assert(DRM_IOCTL_SYNCOBJ_RESET == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET, "ioctl#: SYNCOBJ_RESET");
_Static_assert(DRM_IOCTL_SYNCOBJ_SIGNAL == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, "ioctl#: SYNCOBJ_SIGNAL");
_Static_assert(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, "ioctl#: SYNCOBJ_TIMELINE_WAIT");
_Static_assert(DRM_IOCTL_SYNCOBJ_QUERY == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, "ioctl#: SYNCOBJ_QUERY");
_Static_assert(DRM_IOCTL_SYNCOBJ_TRANSFER == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER, "ioctl#: SYNCOBJ_TRANSFER");
_Static_assert(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL == NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, "ioctl#: SYNCOBJ_TIMELINE_SIGNAL");

static const struct ioctl_expect g_ioctls[] = {
    {"GET_PARAMS", DRM_IOCTL_ASAHI_GET_PARAMS, NTASI_KMD_UAPI_IOCTL_GET_PARAMS},
    {"GET_TIME", DRM_IOCTL_ASAHI_GET_TIME, NTASI_KMD_UAPI_IOCTL_GET_TIME},
    {"VM_CREATE", DRM_IOCTL_ASAHI_VM_CREATE, NTASI_KMD_UAPI_IOCTL_VM_CREATE},
    {"VM_DESTROY", DRM_IOCTL_ASAHI_VM_DESTROY, NTASI_KMD_UAPI_IOCTL_VM_DESTROY},
    {"VM_BIND", DRM_IOCTL_ASAHI_VM_BIND, NTASI_KMD_UAPI_IOCTL_VM_BIND},
    {"GEM_CREATE", DRM_IOCTL_ASAHI_GEM_CREATE, NTASI_KMD_UAPI_IOCTL_GEM_CREATE},
    {"GEM_MMAP_OFFSET", DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET},
    {"GEM_BIND_OBJECT", DRM_IOCTL_ASAHI_GEM_BIND_OBJECT, NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT},
    {"QUEUE_CREATE", DRM_IOCTL_ASAHI_QUEUE_CREATE, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE},
    {"QUEUE_DESTROY", DRM_IOCTL_ASAHI_QUEUE_DESTROY, NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY},
    {"SUBMIT", DRM_IOCTL_ASAHI_SUBMIT, NTASI_KMD_UAPI_IOCTL_SUBMIT},
    {"SYNCOBJ_CREATE", DRM_IOCTL_SYNCOBJ_CREATE, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE},
    {"SYNCOBJ_DESTROY", DRM_IOCTL_SYNCOBJ_DESTROY, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY},
    {"SYNCOBJ_WAIT", DRM_IOCTL_SYNCOBJ_WAIT, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT},
    {"SYNCOBJ_RESET", DRM_IOCTL_SYNCOBJ_RESET, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET},
    {"SYNCOBJ_SIGNAL", DRM_IOCTL_SYNCOBJ_SIGNAL, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL},
    {"SYNCOBJ_TIMELINE_WAIT", DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT},
    {"SYNCOBJ_QUERY", DRM_IOCTL_SYNCOBJ_QUERY, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY},
    {"SYNCOBJ_TRANSFER", DRM_IOCTL_SYNCOBJ_TRANSFER, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER},
    {"SYNCOBJ_TIMELINE_SIGNAL", DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL},
};
#define G_IOCTLS_COUNT (sizeof(g_ioctls) / sizeof(g_ioctls[0]))

int main(void)
{
    int fail = 0;

    if (G_IOCTLS_COUNT != 20) {
        printf("kmd-uapi-conformance: abi_ioctl_numbers_check: FAIL: expected 20 table entries, got %zu\n",
               G_IOCTLS_COUNT);
        return 1;
    }

    for (size_t i = 0; i < G_IOCTLS_COUNT; i++) {
        if (g_ioctls[i].real != g_ioctls[i].pinned) {
            /* Unreachable given the _Static_assert block above already
             * compiled -- kept as a runtime belt-and-suspenders check and
             * to give this binary something real to verify at `make test`
             * time, matching house style. */
            printf("kmd-uapi-conformance: FAIL: %s real=0x%08x pinned=0x%08x\n",
                   g_ioctls[i].name, g_ioctls[i].real, g_ioctls[i].pinned);
            fail = 1;
        }
    }

    if (!fail) {
        printf("kmd-uapi-conformance: abi_ioctl_numbers_check: PASS "
               "(20/20 mechanically-derived ioctl numbers agree: 11 PART-1 "
               "asahi + 9 syncobj; GEM_CLOSE covered by struct-layout only, "
               "GEM_MMAP/GEM_MUNMAP are OUR DESIGN with no upstream number "
               "-- see README)\n");
        return 0;
    }
    return 1;
}
