/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_KMD_SYNCOBJ_H
#define NTASI_KMD_SYNCOBJ_H

/*
 * AGX Windows KMD syncobj/fence semantics, host-testable pure state machine.
 * Track C (GPU), prerequisite for the honeykrisp Vulkan sync path
 * (drivers/AppleAgxGpu/README.md SS3, "Synchronization: a Windows
 * vk_sync backend").
 *
 * WHY THIS EXISTS (VERIFIED chain, see drivers/AppleAgxGpu/README.md
 * SS3.1-3.2): Mesa's Vulkan runtime no longer calls drmSyncobj* directly --
 * every sync op routes through `struct util_sync_provider`
 * (src/util/u_sync_provider.h:15-38 in the mesa-agx-failclosed-g15-g17
 * worktree), whose verb set is exactly the DRM syncobj family: create,
 * destroy, handle_to_fd, fd_to_handle, import/export_sync_file, wait, reset,
 * signal, timeline_signal, timeline_wait, query, transfer. honeykrisp's
 * hk_queue.c has six direct drmSyncobj* call sites that become provider
 * calls on Windows:
 *
 *   hk_queue.c:58,72   drmSyncobjTransfer   (queue_submit_empty -- ties an
 *                      empty submit's wait fences into the queue timeline,
 *                      then the queue timeline into each out-fence, instead
 *                      of submitting a no-op job)
 *   hk_queue.c:899-904 drmSyncobjTimelineWait with
 *                      DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (AGX_DBG_SYNC
 *                      debug wait for completion)
 *   hk_queue.c:976     drmSyncobjCreate      (per-queue timeline, flags=0)
 *   hk_queue.c:985-990 drmSyncobjTimelineSignal (pre-signal the fresh queue
 *                      timeline to value 1 -- queue timelines start at 1,
 *                      not 0, so a wait for "the queue's Nth submission" can
 *                      use plain increasing values)
 *   hk_queue.c:999     drmSyncobjDestroy
 *   hk_queue.c:805-809 (queue_submit) ties DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ
 *                      to ++queue->drm.timeline_value as the final out-sync
 *                      of every real submission -- the queue timeline is
 *                      monotonically increasing, one point per submit.
 *
 * The KMD ioctl family this module models (SYNCOBJ_CREATE/DESTROY/SIGNAL/
 * RESET/TIMELINE_SIGNAL/TIMELINE_WAIT/WAIT/QUERY/TRANSFER, per the doc's
 * SS3.1 item 1) is DRM-uapi SEMANTICS, reimplemented from:
 *   (a) the published uapi struct/flag contract -- struct drm_syncobj_create,
 *       _destroy, _handle, _transfer, _wait, _timeline_wait and the
 *       DRM_SYNCOBJ_{CREATE_SIGNALED,WAIT_FLAGS_WAIT_ALL,
 *       WAIT_FLAGS_WAIT_FOR_SUBMIT,WAIT_FLAGS_WAIT_AVAILABLE},
 *       DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED constants (dual MIT/GPL
 *       uapi header, include/drm-uapi/drm.h:894-999 in the mesa worktree --
 *       this is the documented ABI contract, not the kernel's internal
 *       drm_syncobj.c implementation);
 *   (b) Mesa's CALLER contract for that uapi -- src/util/u_sync_provider.h
 *       (MIT, Copyright Google Inc.) and src/vulkan/runtime/vk_drm_syncobj.c
 *       (MIT, Copyright Intel/Red Hat/Bas Nieuwenhuizen), which show exactly
 *       how honeykrisp expects each op to behave: WAIT_ALL absent means
 *       wait-any (vk_drm_syncobj.c:324-326: `if (!(wait_flags &
 *       VK_SYNC_WAIT_ANY)) syncobj_wait_flags |= DRM_SYNCOBJ_WAIT_FLAGS_
 *       WAIT_ALL;`, i.e. the DRM-level ALL flag is set only when Vulkan did
 *       NOT ask for wait-any); a wait for timeline point 0 is a documented
 *       no-op (vk_drm_syncobj.c:307-312, "wait values of 0 ... it's safe to
 *       skip them because a wait for 0 is a no-op"); binary objects use
 *       DRM_SYNCOBJ_CREATE_SIGNALED only when NOT timeline-flagged, timeline
 *       objects get their initial value via a timeline_signal call instead
 *       (vk_drm_syncobj.c:54-56,64-71 in vk_drm_syncobj_init); query with
 *       flags=0 reads the last SIGNALED point (vk_drm_syncobj_get_value,
 *       vk_drm_syncobj.c:156-169, `device->sync->query(..., 0)`).
 *
 * GPL NOTICE: the Linux DRM core's actual syncobj implementation
 * (drivers/gpu/drm/drm_syncobj.c) is GPL-2.0 and is NOT read, copied, or
 * translated here. Every rule below is derived from the two MIT sources
 * above (the published uapi struct/flag shapes, and Mesa's own MIT runtime
 * code that calls them) plus this project's own design choices where the
 * uapi is silent, each called out explicitly as "OUR DESIGN" below.
 *
 * MODEL SHAPE: a pure, deterministic, in-memory state machine. No threads,
 * no OS waits, no wall-clock time -- SS3.2 of the port doc says to "design/
 * test the whole semantic model as a pure state machine ... before any
 * kernel code exists" and to replay hk's exact idioms (transfer-chains from
 * empty submits, monotone queue timelines). Time is modeled as a logical
 * event sequence: `store->clock` increments by one on every state-mutating
 * call (create/destroy/signal/reset/submit/timeline_signal/transfer); a
 * wait's deadline is an ABSOLUTE clock value (mirroring the uapi's own
 * absolute-timeout convention -- both struct drm_syncobj_wait and struct
 * drm_syncobj_timeline_wait comment their timeout_nsec field "absolute
 * timeout", drm.h:930-931,950-951), so a test can
 * advance time explicitly with ntasi_kmd_syncobj_advance() instead of
 * sleeping.
 *
 * OBJECT MODEL -- REVISED (was: "each syncobj is created as exactly one
 * kind, BINARY or TIMELINE" -- see git history / gpu/agxkmd/README.md
 * "Known gap" for the superseded version and why it was wrong):
 *
 * A syncobj's kind is NOT fixed at create() time. create() may still be
 * told a kind up front (NTASI_KMD_SYNCOBJ_BINARY / _TIMELINE) for callers
 * that legitimately know it (e.g. a D3D12 fence, which the D3D12 API itself
 * defines as always-timeline -- gpu/d3d12-agx/core/d3d12agx_object.c), but
 * it may also be created NTASI_KMD_SYNCOBJ_UNTYPED, matching the REAL
 * drm_syncobj_create ioctl, whose struct (drm.h:894-898) has only `handle`
 * (out) and `flags` (CREATE_SIGNALED) -- no kind field at all. An UNTYPED
 * object's kind is fixed, permanently, by the FIRST kind-implying operation
 * performed on it afterward: signal()/reset() -> BINARY; submit()/
 * timeline_signal()/a nonzero-point transfer()/a nonzero-point wait_begin()
 * point -> TIMELINE. From then on it behaves exactly as if it had been
 * created with that kind (including rejecting the OTHER family with
 * ERR_WRONG_KIND / ERR_ARGUMENT, unchanged from before) -- this module still
 * enforces "one object, one kind for its whole life", matching how every
 * real vk_sync instance in Mesa is used (exclusively one kind or the other
 * via its VK_SYNC_IS_TIMELINE flag, never mixed). What changed is only WHEN
 * that kind gets pinned: at create() if the caller supplies one, or lazily
 * at first use if it doesn't.
 *
 * WHY THIS CHANGED (VERIFIED, without reading GPL kernel source): honeykrisp
 * itself proves a kind-less create composes with immediate timeline usage.
 * hk_queue_init() calls `drmSyncobjCreate(dev->dev.fd, 0, &queue->drm.syncobj)`
 * (hk_queue.c:976, flags=0, no kind -- there is no kind parameter to pass)
 * and, ten lines later with NO intervening use of the handle, calls
 * `drmSyncobjTimelineSignal(dev->dev.fd, &queue->drm.syncobj, &initial_value,
 * 1)` (hk_queue.c:985-990) on the SAME handle -- and this is the literal,
 * unconditional per-queue init path for every honeykrisp Vulkan device, so
 * it necessarily works on real Linux. Generalizing: `vk_drm_syncobj_init()`
 * (src/vulkan/runtime/vk_drm_syncobj.c:47-75 in the mesa-agx-failclosed-
 * g15-g17 worktree, MIT, the shared init path behind EVERY vk_sync object
 * Mesa's DRM backend creates, semaphores and fences alike) calls
 * `device->sync->create(device->sync, flags, &sobj->syncobj)` (line 58) --
 * `flags` carries only DRM_SYNCOBJ_CREATE_SIGNALED, and only when
 * `!(sync->flags & VK_SYNC_IS_TIMELINE)` (line 55) -- then, separately, if
 * `(sync->flags & VK_SYNC_IS_TIMELINE) && initial_value` (line 64), calls
 * `device->sync->timeline_signal(...)` (line 65) on the SAME just-created
 * handle to seed it. create() itself never learns whether the object being
 * created is meant to be a timeline; util_sync_provider's own `create`
 * signature (src/util/u_sync_provider.h:16, MIT) is
 * `int (*create)(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)`
 * -- no kind parameter exists anywhere in Mesa's own caller contract for
 * this op, matching the uapi 1:1. So the ORIGINAL "each syncobj is created
 * as exactly one kind" design in this module was an invented over-
 * constraint with no basis in either the uapi or Mesa's usage of it: it
 * blocked the single most basic honeykrisp call sequence there is
 * (hk_queue_init itself, i.e. vkCreateDevice) for no compensating benefit,
 * since every one of the misuse-catching properties the old design bought
 * (rejecting a binary-signal on a handle already used as a timeline, etc.)
 * is fully preserved by fixing the kind at FIRST USE instead of at CREATE --
 * see gpu/agxkmd/README.md "Known gap" for the full resolution writeup.
 *
 * WAIT-BEFORE-SIGNAL / WAIT-FOR-SUBMIT (VERIFIED semantics target,
 * honeykrisp-windows-port.md SS3.2): "timeline_wait with
 * DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT must block until the point
 * *materializes* then signals". This module splits "materializes" and
 * "signals" into two distinct mutating calls -- ntasi_kmd_syncobj_submit()
 * (a future point has been promised, e.g. the SUBMIT ioctl attaching an
 * out-sync) and ntasi_kmd_syncobj_timeline_signal() (that point actually
 * completed, e.g. the GPU-completion IRQ/DPC) -- so a waiter can be pinned
 * in the intermediate "materialized but not yet signaled" state, exactly
 * the gap DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT exists to wait through.
 * Without that flag, waiting on a point that has never been submitted
 * returns NTASI_KMD_SYNCOBJ_WAIT_ENOENT immediately instead of blocking.
 *
 * TRANSFER (hk_queue.c:58,72, u_sync_provider.h:33-34): copies/links a point
 * of one object into a point of another. If the source is already signaled
 * at the call, the destination point becomes signaled immediately; if not,
 * a pending edge is recorded and resolved (possibly transitively through a
 * chain of further transfers, as hk's empty-submit path does: wait-syncobj
 * -> queue timeline -> out-fence) the next time anything along that chain
 * is actually signaled. This is OUR DESIGN for what "transfer" must
 * accomplish to make hk_queue.c's queue_submit_empty() idiom work; the uapi
 * struct (drm.h:915-922: src_handle, dst_handle, src_point, dst_point,
 * flags) only fixes the call shape, not this resolution algorithm.
 *
 * Handle/point types intentionally match the kmd-uapi-core mirror of
 * struct drm_asahi_sync (kmd_uapi.h:410-426: uint32_t handle, uint64_t
 * timeline_value, enum {SYNCOBJ, TIMELINE_SYNCOBJ}) -- the handles this
 * store hands out are exactly what a SUBMIT ioctl's sync array would
 * reference.
 *
 * Pure C11 (stdint/stdbool/stddef only), no malloc, no threads, no MMIO/WDK.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bounded, fixed-size tables -- no dynamic allocation, matching the rest of
 * this project's pure-model seams (apple-dart-core, vgic-model). Sized well
 * above anything a single test scenario or a real per-queue/per-submission
 * working set needs. */
#define NTASI_KMD_SYNCOBJ_MAX_OBJECTS     64u
#define NTASI_KMD_SYNCOBJ_MAX_EDGES       64u
#define NTASI_KMD_SYNCOBJ_MAX_WAITERS     32u
#define NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS 8u

/* Sentinel deadline meaning "never times out", mirroring the INT64_MAX
 * absolute-timeout idiom hk_queue.c:901-903 passes to drmSyncobjTimelineWait
 * for its debug completion wait. */
#define NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE UINT64_MAX

/* Structural/argument outcomes, returned by every non-wait entry point and
 * by ntasi_kmd_syncobj_wait_begin()/_wait_poll() for call-shape errors
 * (the WAIT outcome itself -- satisfied/pending/timeout/enoent -- is a
 * separate enum, written through an out-parameter). */
enum ntasi_kmd_syncobj_status {
    NTASI_KMD_SYNCOBJ_OK = 0,
    NTASI_KMD_SYNCOBJ_ERR_ARGUMENT = -1,   /* bad flags/count/NULL/zero-size */
    NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND = -2,  /* handle or waiter id unknown */
    NTASI_KMD_SYNCOBJ_ERR_NO_SPACE = -3,   /* object/edge/waiter table full */
    NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND = -4, /* e.g. signal() on a TIMELINE handle */
    NTASI_KMD_SYNCOBJ_ERR_BUSY = -5,       /* submission still owns object */
};

enum ntasi_kmd_syncobj_kind {
    NTASI_KMD_SYNCOBJ_BINARY = 0,
    NTASI_KMD_SYNCOBJ_TIMELINE = 1,
    /* create()-only: defer the kind decision to the first kind-implying
     * operation performed on the handle afterward (see "OBJECT MODEL --
     * REVISED" above). This is the literal, faithful reading of the real
     * kind-less drm_syncobj_create ioctl and is what ioctl_sync.c now
     * passes for every SYNCOBJ_CREATE. Never appears as an ERROR condition
     * by itself -- an object can remain UNTYPED indefinitely if nothing
     * kind-implying is ever done to it (e.g. it is only ever waited on at
     * point 0, or transferred at point 0, both of which are valid no-ops
     * for either eventual kind and so do NOT commit one). */
    NTASI_KMD_SYNCOBJ_UNTYPED = 2,
};

/* create() flags -- mirrors DRM_SYNCOBJ_CREATE_SIGNALED (drm.h:896). Valid
 * for NTASI_KMD_SYNCOBJ_BINARY or NTASI_KMD_SYNCOBJ_UNTYPED (see
 * vk_drm_syncobj_init, vk_drm_syncobj.c:54-56: the flag is set only
 * "if (!(sync->flags & VK_SYNC_IS_TIMELINE) && initial_value)" -- i.e. real
 * callers never set it for a timeline-intended object, so it is itself a
 * kind-implying signal: create(UNTYPED, CREATE_SIGNALED) commits the new
 * object to BINARY, already-signaled, on the spot. Rejected
 * (ERR_ARGUMENT) when combined with an explicit kind of TIMELINE, unchanged
 * from before. A timeline object's initial value is instead applied via
 * timeline_signal, vk_drm_syncobj.c:64-71). */
#define NTASI_KMD_SYNCOBJ_CREATE_SIGNALED (1u << 0)

/* wait() flags -- mirrors DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL /
 * _WAIT_FOR_SUBMIT / _WAIT_AVAILABLE. AVAILABLE tests whether a current
 * fence payload has been materialized, independently of completion. */
#define NTASI_KMD_SYNCOBJ_WAIT_ALL        (1u << 0)
#define NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT (1u << 1)
#define NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE  (1u << 2)

/* query() flags -- mirrors DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED
 * (drm.h:994): flags=0 reads the last SIGNALED point (VERIFIED
 * vk_drm_syncobj_get_value, vk_drm_syncobj.c:156-169); this flag instead
 * reads the last point a submission has promised ("materialized"). */
#define NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED (1u << 0)

/* transfer() has no defined flags in the uapi struct beyond the reserved
 * field (drm.h:915-922); every observed caller passes 0
 * (hk_queue.c:58,72). Only 0 is accepted. */

/* Outcome of evaluating a registered wait against the store's CURRENT
 * state. */
enum ntasi_kmd_syncobj_wait_result {
    NTASI_KMD_SYNCOBJ_WAIT_SATISFIED = 0, /* condition holds now */
    NTASI_KMD_SYNCOBJ_WAIT_PENDING = 1,   /* not yet; poll again after a
                                            * later signal/submit/transfer */
    NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT = 2,   /* deadline_tick reached, still
                                            * unsatisfied */
    NTASI_KMD_SYNCOBJ_WAIT_ENOENT = 3,    /* a required timeline point was
                                            * never submitted and
                                            * WAIT_FOR_SUBMIT was not set */
    NTASI_KMD_SYNCOBJ_WAIT_FAILED = 4,    /* the GPU terminalized a required
                                            * output with a failed outcome */
};

/* One (handle, point) pair in a wait or transfer call. `point` is ignored
 * (must be 0) for a BINARY handle; for a TIMELINE handle, point 0 is always
 * trivially satisfied (VERIFIED no-op convention, vk_drm_syncobj.c:307-312).
 * Mirrors struct drm_asahi_sync {handle, timeline_value} (kmd-uapi-core
 * kmd_uapi.h:418-422) and the flattened struct drm_syncobj_timeline_wait
 * {handles[], points[]} arrays (drm.h:946-964). */
struct ntasi_kmd_syncobj_point {
    uint32_t handle;
    uint64_t point;
};

/* --- Internal storage. Part of this header only so the store can be a
 * plain stack/static value with no dynamic allocation (same convention as
 * apple-dart-core / vgic-model); callers use the ntasi_kmd_syncobj_* API
 * below, not these fields directly. --- */

struct ntasi_kmd_syncobj_object_state {
    bool in_use;
    enum ntasi_kmd_syncobj_kind kind; /* BINARY, TIMELINE, or (until first
                                        * kind-implying use) UNTYPED */
    bool binary_signaled;      /* BINARY payload; also the default/UNTYPED
                                 * payload -- an UNTYPED object behaves like
                                 * an unsignaled BINARY one for satisfaction
                                 * purposes until something commits its kind
                                 * (see ensure_kind() in the .c file) */
    bool binary_failed;        /* current binary payload was released by a
                                 * failed GPU outcome, not a success */
    bool binary_output_attached; /* current binary payload is still the one
                                   * retained by submission_refs. RESET
                                   * replaces only the current payload; the
                                   * old immutable async fence remains live. */
    uint64_t signaled_point;   /* TIMELINE: highest point actually completed */
    uint64_t submitted_point;  /* TIMELINE: highest point ever materialized
                                 * (promised by submit(), timeline_signal(),
                                 * or a transfer() targeting it) */
    bool timeline_failed;
    uint64_t failed_point;     /* earliest failed non-zero timeline point */
    uint32_t submission_refs;  /* unique armed submissions awaiting outcome */
};

struct ntasi_kmd_syncobj_edge_state {
    bool in_use;
    uint32_t dst_handle;
    uint64_t dst_point;
    uint32_t src_handle;
    uint64_t src_point;
};

struct ntasi_kmd_syncobj_waiter_state {
    bool in_use;
    struct ntasi_kmd_syncobj_point points[NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS];
    uint32_t count;
    uint32_t flags;
    uint64_t deadline_tick;
};

struct ntasi_kmd_syncobj_store {
    struct ntasi_kmd_syncobj_object_state objects[NTASI_KMD_SYNCOBJ_MAX_OBJECTS];
    struct ntasi_kmd_syncobj_edge_state edges[NTASI_KMD_SYNCOBJ_MAX_EDGES];
    struct ntasi_kmd_syncobj_waiter_state waiters[NTASI_KMD_SYNCOBJ_MAX_WAITERS];
    uint64_t clock;
};

/* One output fence attached to a GPU submission. Binary outputs replace the
 * current payload with an unsignaled fence and require point==0; timeline
 * outputs materialize point without signaling it. */
struct ntasi_kmd_syncobj_output {
    enum ntasi_kmd_syncobj_kind kind;
    uint32_t handle;
    uint64_t point;
};

struct ntasi_kmd_syncobj_output_tx_record {
    uint32_t slot;
    struct ntasi_kmd_syncobj_object_state before;
    struct ntasi_kmd_syncobj_object_state after;
};

/* Intentionally pool-sized for kernel callers. PREPARED is mutation-free;
 * APPLIED may be rolled back while the caller still holds its sync lock. */
struct ntasi_kmd_syncobj_output_transaction {
    struct ntasi_kmd_syncobj_output_tx_record
        records[NTASI_KMD_SYNCOBJ_MAX_OBJECTS];
    uint64_t before_clock;
    uint32_t record_count;
    uint8_t state;
};

void ntasi_kmd_syncobj_store_init(struct ntasi_kmd_syncobj_store *store);

/* SYNCOBJ_CREATE / SYNCOBJ_DESTROY. Handles are 1-based (0 is never valid),
 * matching DRM's own "handle 0 is invalid" convention. `kind` may be
 * NTASI_KMD_SYNCOBJ_UNTYPED -- the faithful mirror of the real, kind-less
 * drm_syncobj_create ioctl -- to defer the kind decision to first use (see
 * "OBJECT MODEL -- REVISED" above); this is what ioctl_sync.c passes for
 * every real SYNCOBJ_CREATE. A caller that already knows the eventual kind
 * (e.g. a D3D12 fence, always-timeline by the D3D12 API's own definition)
 * may still pass BINARY/TIMELINE directly, unchanged from before. */
int ntasi_kmd_syncobj_create(struct ntasi_kmd_syncobj_store *store,
                              enum ntasi_kmd_syncobj_kind kind, uint32_t flags,
                              uint32_t *out_handle);
int ntasi_kmd_syncobj_destroy(struct ntasi_kmd_syncobj_store *store, uint32_t handle);

/* SYNCOBJ_SIGNAL / SYNCOBJ_RESET -- BINARY handles only (drmSyncobjSignal /
 * drmSyncobjReset via util_sync_provider::signal/reset,
 * u_sync_provider.h:24-25). On an UNTYPED handle, this IS the kind-implying
 * operation: it commits the handle to BINARY and proceeds. On an
 * already-TIMELINE handle, rejected with ERR_WRONG_KIND, unchanged. RESET
 * may replace the current payload while an older GPU output is retained;
 * completion of that old output then drops its reference without signaling
 * the replacement payload. */
int ntasi_kmd_syncobj_signal(struct ntasi_kmd_syncobj_store *store, uint32_t handle);
int ntasi_kmd_syncobj_reset(struct ntasi_kmd_syncobj_store *store, uint32_t handle);

/* Materializes a future point ("a submission has promised to signal this")
 * without completing it -- the "materializes" half of "materializes then
 * signals" (honeykrisp-windows-port.md SS3.2). TIMELINE handles only (an
 * UNTYPED handle is committed to TIMELINE by this call, THE fix for
 * hk_queue.c:976,985-990's create-then-timeline-signal idiom -- see
 * "OBJECT MODEL -- REVISED"). Not a literal libdrm ioctl name; this is the
 * KMD-internal half-step SUBMIT performs when it registers a timeline
 * out-sync (drm_asahi_submit's out-syncs, hk_queue.c:799-809), modeled as
 * its own call so a WAIT_FOR_SUBMIT waiter has something distinct to
 * unblock on before the point actually signals. */
int ntasi_kmd_syncobj_submit(struct ntasi_kmd_syncobj_store *store, uint32_t handle,
                              uint64_t point);

/* Atomically materializes an entire submission's timeline out-sync set.
 * Every handle/kind is preflighted before any object is mutated, so a bad
 * later element cannot leave earlier points promised forever.  Duplicate
 * handles are legal and clamp to the maximum point in the batch. */
int ntasi_kmd_syncobj_submit_many(struct ntasi_kmd_syncobj_store *store,
                                   const struct ntasi_kmd_syncobj_point *points,
                                   uint32_t count);

/* Reversible mixed binary/timeline output-fence materialization. The caller
 * serializes prepare -> apply -> commit, or apply -> rollback -> abort. */
int ntasi_kmd_syncobj_output_prepare(
    const struct ntasi_kmd_syncobj_store *store,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t count,
    struct ntasi_kmd_syncobj_output_transaction *transaction);
int ntasi_kmd_syncobj_output_apply(
    struct ntasi_kmd_syncobj_store *store,
    struct ntasi_kmd_syncobj_output_transaction *transaction);
int ntasi_kmd_syncobj_output_rollback(
    struct ntasi_kmd_syncobj_store *store,
    struct ntasi_kmd_syncobj_output_transaction *transaction);
int ntasi_kmd_syncobj_output_commit(
    struct ntasi_kmd_syncobj_output_transaction *transaction);
int ntasi_kmd_syncobj_output_abort(
    struct ntasi_kmd_syncobj_output_transaction *transaction);
/* Atomically terminates a completed or failed submission's full output set.
 * Failure status is carried by the queue outcome; every sync wait is still
 * released so device-loss handling cannot deadlock behind an orphan fence. */
int ntasi_kmd_syncobj_output_signal_many(
    struct ntasi_kmd_syncobj_store *store,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t count);
/* Same exact-once terminal transition, but retains whether the queue outcome
 * succeeded so a fence wait cannot turn GPU device loss into success. */
int ntasi_kmd_syncobj_output_complete_many(
    struct ntasi_kmd_syncobj_store *store,
    const struct ntasi_kmd_syncobj_output *outputs, uint32_t count,
    bool succeeded);

/* Read-only bridge query for asynchronous submit dependency capture. It
 * validates the caller-declared UAPI kind without committing an UNTYPED
 * object. Timeline point zero is satisfied; binary point must be zero. */
int ntasi_kmd_syncobj_is_signaled(
    const struct ntasi_kmd_syncobj_store *store,
    enum ntasi_kmd_syncobj_kind kind, uint32_t handle, uint64_t point,
    bool *out_signaled);

/* SYNCOBJ_TIMELINE_SIGNAL (drmSyncobjTimelineSignal /
 * util_sync_provider::timeline_signal, u_sync_provider.h:26-27). Also
 * materializes the point if it hadn't been already (signaling implies it
 * existed). TIMELINE handles only (UNTYPED -> TIMELINE on first call, same
 * as submit() above -- this is the exact op hk_queue.c:985-990 calls on a
 * handle created kind-lessly ten lines earlier). Monotonic: signaling a
 * point <= the current signaled_point is accepted as a no-op clamp, not an
 * error (OUR DESIGN choice for a permissive, always-total state machine). */
int ntasi_kmd_syncobj_timeline_signal(struct ntasi_kmd_syncobj_store *store,
                                       uint32_t handle, uint64_t point);

/* SYNCOBJ_TIMELINE_QUERY (util_sync_provider::query, u_sync_provider.h:31-32).
 * TIMELINE handles only -- INCLUDING that an UNTYPED handle is rejected with
 * ERR_WRONG_KIND rather than committed to TIMELINE, unlike every other
 * kind-implying entry point. This is deliberate, not an oversight: query()
 * takes a `const store *` (read-only, by design -- see the .c file's
 * top-of-file note on why query()/evaluate() must stay pure functions of
 * the object table), so it structurally cannot commit a kind the way a
 * mutating call does; rather than silently guess what an unestablished
 * handle "must" mean, this fails closed. No VERIFIED caller needs
 * query()-as-first-use: every real query() site in Mesa's own runtime only
 * ever runs against a `vk_sync` already known VK_SYNC_IS_TIMELINE, which by
 * construction has already had create()/timeline_signal() establish it.
 * flags=0 -> last SIGNALED point; flags=NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED
 * -> last MATERIALIZED point. */
int ntasi_kmd_syncobj_query(const struct ntasi_kmd_syncobj_store *store, uint32_t handle,
                             uint32_t flags, uint64_t *out_point);

/* SYNCOBJ_TRANSFER (drmSyncobjTransfer / util_sync_provider::transfer,
 * u_sync_provider.h:33-34; VERIFIED usage hk_queue.c:58,72). See the
 * "TRANSFER" discussion above for the resolution rule. `flags` must be 0.
 * A NONZERO dst_point or src_point against an UNTYPED handle commits that
 * handle to TIMELINE (nonzero points are structurally meaningless for
 * BINARY, so this is unambiguous -- see "OBJECT MODEL -- REVISED"); a
 * mismatch against an ALREADY-established kind is ERR_ARGUMENT, unchanged
 * from before. A ZERO point against an UNTYPED handle commits nothing (0 is
 * a valid, differently-satisfied value for either eventual kind -- see the
 * .c file's ensure_kind()/propagate() notes for how that ambiguity is
 * resolved conservatively). */
int ntasi_kmd_syncobj_transfer(struct ntasi_kmd_syncobj_store *store,
                                uint32_t dst_handle, uint64_t dst_point,
                                uint32_t src_handle, uint64_t src_point,
                                uint32_t flags);

/*
 * SYNCOBJ_WAIT / SYNCOBJ_TIMELINE_WAIT, split into register-then-poll since
 * this is a synchronous, single-threaded state machine with no real
 * blocking: ntasi_kmd_syncobj_wait_begin() enqueues the wait (a "waiter",
 * mirroring the doc's own phrasing "waiter enqueued before the signaling
 * submit resolves, then released") and evaluates it once against the
 * CURRENT state; ntasi_kmd_syncobj_wait_poll() re-evaluates the same waiter
 * later, after the caller has driven further signal/submit/transfer calls
 * (i.e. advanced the event sequence) and/or ntasi_kmd_syncobj_advance()'d
 * the logical clock.
 *
 * `points`/`count`: 1..NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS handles to wait on.
 *   A NONZERO point against an UNTYPED handle commits it to TIMELINE (same
 *   rule as transfer(), "OBJECT MODEL -- REVISED" above); a nonzero point
 *   against an ALREADY-BINARY handle is ERR_ARGUMENT, unchanged. wait_begin()
 *   is therefore also a kind-implying operation, not just signal/submit/
 *   timeline_signal/transfer.
 * `flags`: NTASI_KMD_SYNCOBJ_WAIT_ALL (absent = wait-ANY, VERIFIED
 *   vk_drm_syncobj.c:324-326) | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT |
 *   NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE.
 * `deadline_tick`: an ABSOLUTE value of ntasi_kmd_syncobj_clock() (mirrors
 *   the uapi's absolute-timeout convention, drm.h:930-931,950-951); pass
 *   NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE to never time out.
 * `*out_first_index`: index into `points[]` of the first satisfied point;
 *   valid only when NTASI_KMD_SYNCOBJ_WAIT_ALL was NOT set (mirrors
 *   "first_signaled: only valid when not waiting all", drm.h:934). May be
 *   NULL if the caller does not need it.
 *
 * Both functions return NTASI_KMD_SYNCOBJ_OK on a structurally valid call
 * (even when the wait outcome is PENDING/TIMEOUT/ENOENT -- that outcome is
 * reported through *out_result) or an ERR_* status for a bad handle/flags/
 * table-full condition.
 */
int ntasi_kmd_syncobj_wait_begin(struct ntasi_kmd_syncobj_store *store,
                                  const struct ntasi_kmd_syncobj_point *points,
                                  uint32_t count, uint32_t flags, uint64_t deadline_tick,
                                  uint32_t *out_waiter_id,
                                  enum ntasi_kmd_syncobj_wait_result *out_result,
                                  uint32_t *out_first_index);

int ntasi_kmd_syncobj_wait_poll(struct ntasi_kmd_syncobj_store *store, uint32_t waiter_id,
                                 enum ntasi_kmd_syncobj_wait_result *out_result,
                                 uint32_t *out_first_index);

/* Release a waiter slot early (e.g. after a terminal result, or on
 * cancellation). Safe to call on an id already released; a no-op then. */
void ntasi_kmd_syncobj_wait_cancel(struct ntasi_kmd_syncobj_store *store, uint32_t waiter_id);

/* The logical event-sequence clock (see "MODEL SHAPE" above). */
uint64_t ntasi_kmd_syncobj_clock(const struct ntasi_kmd_syncobj_store *store);

/* Advance the logical clock by `ticks` with no other state change -- lets a
 * test reach a wait's deadline_tick deterministically without needing to
 * fabricate unrelated signal/submit calls. */
void ntasi_kmd_syncobj_advance(struct ntasi_kmd_syncobj_store *store, uint64_t ticks);

#endif
