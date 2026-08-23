/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTAGX_SHIM_H
#define NTAGX_SHIM_H

/*
 * ntagx-shim: a portable, user-mode, in-process fake implementation of the
 * `kmd-uapi-core` ioctl surface (`src/kmd-uapi-core/kmd_uapi.h`), so the
 * honeykrisp Vulkan ICD (`libvulkan_asahi.dll`, cross-built per
 * `gpu/honeykrisp-port/BUILD-STATUS.md`) can be initialized and exercised
 * WITHOUT a real Apple GPU and WITHOUT a real KMD. Track C (GPU),
 * `drivers/AppleAgxGpu/README.md` SS6.2-A ("a user-mode fake (the
 * 'ntagx-shim') implements the whole surface in-process for ICD smoke
 * tests") and the H2 milestone ("ICD loads ... against the ntagx-shim
 * fake", SS7).
 *
 * WHAT THIS IS: a single-process, single-threaded, deterministic state
 * machine that answers every recognized ioctl from `kmd_uapi.h` (the 11
 * pinned DRM-mirror ioctls plus the 12-id Windows syncobj/GEM extension,
 * ids 11-22) the way a real KMD's dispatch routine would, EXCEPT it never
 * touches a GPU: BOs are ordinary `malloc()`'d host memory, VM binds are
 * bookkeeping only (no real MMU), and SUBMIT either resolves immediately
 * (an EMPTY submit -- no cmdbuf payload -- is fence-only, matching
 * `drivers/AppleAgxGpu/README.md`'s "empty submits are ... fence-
 * only, GPU-free", VERIFIED `hk_queue.c:45-77` behavior) or is accepted-
 * but-not-executed with a clearly-defined "no GPU" status (a well-formed
 * non-empty submit).
 *
 * WHAT THIS IS NOT: it does not decode/execute GPU command streams, does
 * not model firmware, interrupts, page faults, or real virtual memory, and
 * its `GET_PARAMS` block is EXPLICITLY FAKE (see `ntagx_shim_fake_params()`
 * below) -- never real T8103/G13 hardware facts. This module exists solely
 * to let the *userspace* driver stack (UMD ioctl marshalling, syncobj
 * plumbing, Vulkan loader enumeration) come up and be smoke-tested on any
 * host, per this task's charter: "the cheapest path to proving the driver
 * actually comes up."
 *
 * BUILT ON, NOT REIMPLEMENTED: this module reuses two existing, already
 * host-tested sibling seams instead of re-deriving their semantics:
 *
 *   - `src/kmd-uapi-core/kmd_uapi.h` (+ `.c`) for every argument struct,
 *     enum, and the `ntasi_kmd_uapi_cmd_to_ctl()` dispatch table -- this
 *     module's `cmd` values ARE the pinned `NTASI_KMD_UAPI_IOCTL_*` /
 *     `NTASI_KMD_UAPI_IOCTL_SYNCOBJ_*` / `NTASI_KMD_UAPI_IOCTL_GEM_*`
 *     32-bit literals from that header, unchanged.
 *   - `src/kmd-syncobj-core/kmd_syncobj.h` (+ `.c`) for every syncobj
 *     ioctl's actual behavior (binary/timeline objects, transfer chains,
 *     wait-before-signal/WAIT_FOR_SUBMIT). This module's syncobj ioctl
 *     handlers are thin argument-marshalling wrappers around that state
 *     machine -- they do not reimplement create/signal/wait/transfer
 *     logic.
 *
 * `ntagx_shim.h`/`.c` themselves add exactly what those two seams do not
 * provide: a device/context object, in-memory VM/BO/queue tables, and the
 * SUBMIT-level "empty vs non-empty" policy described above.
 *
 * INTEGRATION SHAPE (see README.md "How this backs the ICD on the M1" for
 * the full story): `ntagx_shim_ioctl(handle, cmd, arg)` is deliberately
 * shaped like the `ntagx_ioctl(hdev, drm_cmd, req)` helper
 * `agx_device_win.c` is specified to call (`docs/gpu/
 * honeykrisp-h1-execution.md` SS5.4) -- same three arguments, same `cmd`
 * value space (the pinned Linux-style `drm_cmd` literal, NOT a Windows
 * `CTL_CODE`; that translation, `ntasi_kmd_uapi_cmd_to_ctl()`, exists only
 * to satisfy the NT `DeviceIoControl` calling convention and is skipped
 * entirely for an in-process shim call). A build that wants to run against
 * this shim instead of a real KMD swaps `agx_device_win.c`'s `ntagx_ioctl`
 * body for a direct call to `ntagx_shim_ioctl()`; a real-hardware build
 * keeps the existing `cmd_to_ctl()` + `DeviceIoControl()` path. Either
 * choice is a one-line indirection at the `ntagx_ioctl()` call site (e.g.
 * selected by an env var or a build-time `#ifdef`), not a driver-visible
 * ABI change -- the struct layouts on both sides of that line are
 * byte-identical (`kmd_uapi.h`'s own `_Static_assert`s).
 *
 * SIMPLIFICATIONS, EXPLICITLY FLAGGED (also repeated in README.md):
 *
 *   - GET_PARAMS returns `ntagx_shim_fake_params()` -- labelled fake in
 *     both this file and its own doc comment; never a real hardware value.
 *   - `struct ntasi_kmd_uapi_syncobj_create` has no "kind" (timeline vs
 *     binary) field in the pinned uapi (matching the real DRM struct,
 *     which is deliberately untyped). `kmd-syncobj-core` requires a kind
 *     at creation. This shim resolves that gap with `flags` bit 1,
 *     `NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE` below -- OUR DESIGN, a
 *     shim-private extension of that struct's `flags` field, NOT part of
 *     the pinned `kmd-uapi-core` ABI and NOT sent over any real wire.
 *   - Every "user pointer" field (`pointer`, `userptr`, `syncs`, `cmdbuf`,
 *     `handles`, `points`) is dereferenced directly as an ordinary host
 *     pointer. A real KMD would `copy_from_user`/probe an MDL across an
 *     address-space boundary; this shim has none (caller and "KMD" share
 *     one process), so that boundary is simply absent, not modeled.
 *   - `GEM_MMAP_OFFSET` returns a synthesized, never-cached numeric token
 *     (there is no real `mmap(2)` to hand it to). `GEM_MMAP` (the
 *     Windows-only "OUR DESIGN" op, `kmd_uapi.h` ext id 21) always returns
 *     the BO's real host allocation address and does not honor a nonzero
 *     `fixed_va` placement request (the shim has no MMU/VA control to
 *     enforce one) -- a real KMD must honor it (`agx_bo_map_placed`
 *     requires it, per `honeykrisp-h1-execution.md` row `bo_mmap`).
 *   - `SYNCOBJ_WAIT`/`SYNCOBJ_TIMELINE_WAIT` never block: each call is a
 *     single, immediate evaluation against CURRENT state (register with
 *     `kmd-syncobj-core`, evaluate once, cancel). An unsatisfied-but-still-
 *     within-deadline result is reported as `NTAGX_SHIM_ERR_WOULD_BLOCK`
 *     rather than parking the calling thread -- there are no OS threads or
 *     real time in this module. `timeout_nsec`/`deadline_nsec` are mapped
 *     directly onto `kmd-syncobj-core`'s abstract logical-clock ticks
 *     (`INT64_MAX` -> infinite, matching the `hk_queue.c:901-903` idiom;
 *     any other value used verbatim as an absolute tick) -- there is no
 *     wall-clock relationship, by design.
 *   - A non-empty SUBMIT is validated (header + sync arrays + the
 *     `drm_asahi_cmd_header` chain inside `cmdbuf`, per the render/compute
 *     PAYLOAD-bodies-out-of-scope note in `kmd_uapi.h`) and, if
 *     well-formed, its TIMELINE out-syncs are MATERIALIZED (a
 *     `WAIT_FOR_SUBMIT` waiter can observe "submitted") but never
 *     SIGNALED -- there is no GPU to complete the work, so those points
 *     stay pending forever unless a test (standing in for "the GPU
 *     completion IRQ") calls `SYNCOBJ_TIMELINE_SIGNAL` on them itself. The
 *     ioctl call returns `NTAGX_SHIM_ERR_NO_GPU`, never a fabricated
 *     success.
 *
 * Pure C11 (stdbool/stddef/stdint + host `<stdlib.h>`/`<string.h>` in the
 * .c for `malloc`/`free`/`memcpy` only), no Windows-only APIs, no threads,
 * no MMIO.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kmd_syncobj.h" /* struct ntasi_kmd_syncobj_store, embedded by value */
#include "kmd_uapi.h"     /* NTASI_KMD_UAPI_IOCTL_* cmd literals + arg structs;
                            * callers of ntagx_shim_ioctl() need this too. */

#if defined(__cplusplus)
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Status codes returned by every entry point below. 0 is always success;
 * every failure is a distinct negative value so a test (or a real caller)
 * can tell "malformed call" from "well-formed but no GPU" from "would have
 * blocked" without guessing.
 * ------------------------------------------------------------------------- */
enum ntagx_shim_status {
    NTAGX_SHIM_OK = 0,

    NTAGX_SHIM_ERR_BAD_HANDLE = -1,    /* NULL, never-opened, or already-closed handle */
    NTAGX_SHIM_ERR_BAD_CMD = -2,       /* `cmd` is not one of kmd-uapi-core's pinned
                                         * literals at all (fails ntasi_kmd_uapi_cmd_to_ctl()) */
    NTAGX_SHIM_ERR_UNKNOWN_IOCTL = -3, /* `cmd` IS a pinned literal, but this shim
                                         * deliberately does not implement it
                                         * (GET_TIME, GEM_BIND_OBJECT -- see README) */
    NTAGX_SHIM_ERR_BAD_ARG = -4,       /* NULL arg, MBZ field nonzero, bad enum/flag
                                         * value, bad count, or a referenced handle
                                         * exists but is the wrong syncobj kind */
    NTAGX_SHIM_ERR_NOT_FOUND = -5,     /* referenced vm_id/handle/queue_id/object
                                         * does not exist */
    NTAGX_SHIM_ERR_NO_SPACE = -6,      /* the relevant fixed-size table is full */
    NTAGX_SHIM_ERR_OOM = -7,           /* host malloc() failed for a GEM_CREATE
                                         * backing allocation */
    NTAGX_SHIM_ERR_NO_GPU = -8,        /* SUBMIT was well-formed and non-empty:
                                         * validated and accepted, NOT executed --
                                         * there is no GPU in this shim */
    NTAGX_SHIM_ERR_TIMEOUT = -9,       /* SYNCOBJ_WAIT/TIMELINE_WAIT: deadline_tick
                                         * reached, condition still unmet */
    NTAGX_SHIM_ERR_WAIT_ENOENT = -10,  /* SYNCOBJ_WAIT/TIMELINE_WAIT: a required
                                         * point was never submitted and
                                         * WAIT_FOR_SUBMIT was not set */
    NTAGX_SHIM_ERR_WOULD_BLOCK = -11,  /* SYNCOBJ_WAIT/TIMELINE_WAIT: condition not
                                         * yet met, deadline not yet reached -- this
                                         * shim never blocks, see file header */
};

/* -------------------------------------------------------------------------
 * OUR DESIGN, shim-private extension of `struct ntasi_kmd_uapi_syncobj_
 * create::flags` (kmd_uapi.h:649-655). The pinned struct has no field to
 * choose BINARY vs TIMELINE at creation (matching the real, untyped DRM
 * struct); kmd-syncobj-core requires the kind up front
 * (kmd_syncobj.h "OBJECT MODEL"). Bit 0 of `flags` is the REAL, pinned
 * `NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED`; this shim claims bit 1, which
 * the pinned ABI leaves unused, purely as an in-process signal to THIS
 * shim's dispatcher. It is never sent over any real wire and a real KMD
 * owes it no meaning.
 * ------------------------------------------------------------------------- */
#define NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE (1u << 1)

/* -------------------------------------------------------------------------
 * Fixed-size, in-memory tables -- no dynamic allocation for the shim's own
 * bookkeeping (matching kmd-syncobj-core's convention); the ONLY host
 * `malloc()` this module performs is one per GEM_CREATE, for the BO's own
 * backing store ("allocations are ordinary host memory", per this task).
 * Sized generously for host tests; a shim-only limit, not a hardware one.
 * ------------------------------------------------------------------------- */
#define NTAGX_SHIM_MAX_BOS    64u
#define NTAGX_SHIM_MAX_VMS    8u
#define NTAGX_SHIM_MAX_QUEUES 8u

/* Shim-only sanity caps on ioctl-supplied counts, so a single malformed call
 * cannot force an unbounded walk over caller-controlled memory. Not a
 * hardware limit -- `params_global.max_commands_per_submission` (also fake,
 * see ntagx_shim_fake_params()) is the "hardware-shaped" analogue exposed
 * to a UMD; this is purely this shim's own defensive bound. */
#define NTAGX_SHIM_MAX_SYNCS_PER_SUBMIT 4096u
#define NTAGX_SHIM_MAX_BIND_OPS_PER_CALL 4096u

struct ntagx_shim_bo {
    bool in_use;
    uint64_t size;
    uint32_t flags;   /* ntasi_kmd_uapi_gem_flags */
    uint32_t vm_id;   /* only meaningful if GEM_VM_PRIVATE */
    void *host_mem;   /* the BO's entire backing store: plain malloc()'d host
                        * memory, per this task's "allocations are ordinary
                        * host memory" -- never GPU memory, there is none */
    bool bound;       /* has at least one successful VM_BIND targeted this BO */
    uint32_t bind_vm_id;
    uint64_t bind_addr; /* GPU VA of the most recent successful bind (OUR
                          * DESIGN bookkeeping only -- no real MMU behind it) */
    bool mapped;      /* GEM_MMAP has been called and GEM_MUNMAP has not */
};

struct ntagx_shim_vm {
    bool in_use;
    uint64_t kernel_start;
    uint64_t kernel_end;
};

struct ntagx_shim_queue {
    bool in_use;
    uint32_t vm_id;
    uint32_t priority;
    uint64_t usc_exec_base;
};

/*
 * The device/context object (one per "open \\.\AGX handle"). Deliberately
 * transparent (like kmd_syncobj_store) so a caller can stack/static-
 * allocate it -- this struct itself is never malloc()'d by this module;
 * only individual GEM BOs' backing stores are.
 */
struct ntagx_shim_device {
    bool open;
    struct ntasi_kmd_syncobj_store syncobj;
    struct ntagx_shim_bo bos[NTAGX_SHIM_MAX_BOS];
    struct ntagx_shim_vm vms[NTAGX_SHIM_MAX_VMS];
    struct ntagx_shim_queue queues[NTAGX_SHIM_MAX_QUEUES];
    uint64_t next_mmap_offset_token; /* GEM_MMAP_OFFSET token generator */
};

typedef struct ntagx_shim_device *ntagx_shim_handle_t;

/*
 * Opens `dev` (caller-owned storage, zeroed and initialized here) and
 * writes a handle for it to `*out_handle`. Mirrors "open \\.\AGX" on a real
 * system -- one shim device is one independent VM/BO/queue/syncobj
 * namespace, exactly like one open KMD file handle.
 * Returns NTAGX_SHIM_OK, or NTAGX_SHIM_ERR_BAD_HANDLE if dev/out_handle is NULL.
 */
int ntagx_shim_open(struct ntagx_shim_device *dev, ntagx_shim_handle_t *out_handle);

/*
 * Closes `handle`: frees every still-open GEM BO's host backing store (so a
 * test/caller that forgot GEM_CLOSE calls does not leak) and marks the
 * device closed. Safe to call on NULL or an already-closed handle (no-op).
 * Any ntagx_shim_ioctl() call against `handle` after this returns
 * NTAGX_SHIM_ERR_BAD_HANDLE.
 */
void ntagx_shim_close(ntagx_shim_handle_t handle);

/*
 * The one entry point, shaped so a Windows DeviceIoControl wrapper (or the
 * agx_device_win.c `ntagx_ioctl(hdev, drm_cmd, req)` helper itself, see
 * `drivers/AppleAgxGpu/README.md` SS5.4) can call straight into it:
 *
 *   `handle` -- an open ntagx-shim device (ntagx_shim_open()'s out param).
 *   `cmd`    -- one of kmd-uapi-core's pinned 32-bit ioctl literals, e.g.
 *               NTASI_KMD_UAPI_IOCTL_GET_PARAMS, NTASI_KMD_UAPI_IOCTL_SUBMIT,
 *               NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT (kmd_uapi.h). NOT a
 *               Windows CTL_CODE -- see the file header "INTEGRATION SHAPE"
 *               note for why that translation is unnecessary here.
 *   `arg`    -- pointer to the matching `struct ntasi_kmd_uapi_*` for `cmd`
 *               (e.g. `struct ntasi_kmd_uapi_get_params *` for GET_PARAMS).
 *               Used as BOTH the input and output buffer, exactly like a
 *               METHOD_BUFFERED DeviceIoControl call -- in-place fields
 *               (e.g. `vm_id` out on VM_CREATE) are written back into the
 *               same struct the caller passed in.
 *
 * Returns an `enum ntagx_shim_status` (0 == NTAGX_SHIM_OK). Never crashes
 * on a bad handle, a bad/unknown cmd, or a NULL/malformed arg -- every one
 * of those is a defined negative return, not undefined behavior.
 */
int ntagx_shim_ioctl(ntagx_shim_handle_t handle, uint32_t cmd, void *arg);

/*
 * Pure helper: fills `*out` with the shim's FAKE GET_PARAMS block (also
 * what NTASI_KMD_UAPI_IOCTL_GET_PARAMS returns through the ioctl). Exposed
 * directly so a test (or a caller) can inspect/compare it without going
 * through the ioctl marshalling. See the .c file for exactly which fields
 * are set and why each is an obviously-non-real sentinel, never a T8103/
 * G13 hardware fact. No-op if `out` is NULL.
 */
void ntagx_shim_fake_params(struct ntasi_kmd_uapi_params_global *out);

/*
 * Convenience accessor for the device's embedded kmd-syncobj-core store --
 * lets a test call kmd-syncobj-core entry points directly (e.g.
 * `ntasi_kmd_syncobj_advance()` to reach a WAIT's deadline deterministically,
 * exactly as kmd-syncobj-core's own test suite does) without reaching past
 * this API into `handle->syncobj` itself. Returns NULL for a bad handle.
 */
struct ntasi_kmd_syncobj_store *ntagx_shim_syncobj_store(ntagx_shim_handle_t handle);

#if defined(__cplusplus)
}
#endif

#endif /* NTAGX_SHIM_H */
