/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "ntagx_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("ntagx-shim: FAIL: %s\n", what);
        exit(1);
    }
}

static struct ntasi_kmd_uapi_sync make_sync(uint32_t type, uint32_t handle, uint64_t value)
{
    struct ntasi_kmd_uapi_sync s;

    memset(&s, 0, sizeof(s));
    s.sync_type = type;
    s.handle = handle;
    s.timeline_value = value;
    return s;
}

/* --- Scenario 1: full lifecycle, EMPTY submit signals its out-fence ----- */

static void test_full_lifecycle_empty_submit(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_get_params gp;
    struct ntasi_kmd_uapi_params_global params, expected;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_gem_create gc;
    struct ntasi_kmd_uapi_gem_bind_op bind_op;
    struct ntasi_kmd_uapi_vm_bind vb;
    struct ntasi_kmd_uapi_gem_close gcl;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_syncobj_create sc;
    struct ntasi_kmd_uapi_sync out_sync;
    struct ntasi_kmd_uapi_submit submit;
    struct ntasi_kmd_uapi_syncobj_timeline_array query;
    uint32_t query_handle;
    uint64_t query_point;
    struct ntasi_kmd_uapi_queue_destroy qd;
    struct ntasi_kmd_uapi_vm_destroy vd;
    struct ntasi_kmd_uapi_syncobj_destroy sd;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    /* GET_PARAMS: structurally valid, matches ntagx_shim_fake_params(). */
    memset(&gp, 0, sizeof(gp));
    memset(&params, 0, sizeof(params));
    gp.pointer = (uint64_t)(uintptr_t)&params;
    gp.size = sizeof(params);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GET_PARAMS, &gp) == NTAGX_SHIM_OK, "GET_PARAMS");
    ntagx_shim_fake_params(&expected);
    check(memcmp(&params, &expected, sizeof(params)) == 0, "GET_PARAMS matches ntagx_shim_fake_params()");

    /* VM_CREATE */
    memset(&vc, 0, sizeof(vc));
    vc.kernel_start = 0x10000000ULL;
    vc.kernel_end = 0x20000000ULL;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");
    check(vc.vm_id != 0, "VM_CREATE returns nonzero vm_id");

    /* GEM_CREATE */
    memset(&gc, 0, sizeof(gc));
    gc.size = 4096;
    gc.flags = NTASI_KMD_UAPI_GEM_VM_PRIVATE;
    gc.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CREATE, &gc) == NTAGX_SHIM_OK, "GEM_CREATE");
    check(gc.handle != 0, "GEM_CREATE returns nonzero handle");

    /* VM_BIND ("GEM_BIND" in this task's shorthand -- see kmd_uapi.h's own
     * note that VM_BIND is the ioctl, there is no separate GEM_BIND). */
    memset(&bind_op, 0, sizeof(bind_op));
    bind_op.flags = NTASI_KMD_UAPI_BIND_WRITE;
    bind_op.handle = gc.handle;
    bind_op.offset = 0;
    bind_op.range = 4096;
    bind_op.addr = 0x100000;
    memset(&vb, 0, sizeof(vb));
    vb.vm_id = vc.vm_id;
    vb.num_binds = 1;
    vb.stride = sizeof(bind_op);
    vb.userptr = (uint64_t)(uintptr_t)&bind_op;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_BIND, &vb) == NTAGX_SHIM_OK, "VM_BIND (GEM_BIND)");

    /* GEM_CLOSE */
    memset(&gcl, 0, sizeof(gcl));
    gcl.handle = gc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CLOSE, &gcl) == NTAGX_SHIM_OK, "GEM_CLOSE");

    /* QUEUE_CREATE */
    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    qc.priority = NTASI_KMD_UAPI_PRIORITY_MEDIUM;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE");
    check(qc.queue_id != 0, "QUEUE_CREATE returns nonzero queue_id");

    /* SYNCOBJ_CREATE (timeline, via the shim-private extension bit). */
    memset(&sc, 0, sizeof(sc));
    sc.flags = NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE timeline");
    check(sc.handle != 0, "SYNCOBJ_CREATE returns nonzero handle");

    /* EMPTY SUBMIT: cmdbuf_size == 0, one timeline out-sync. Must resolve
     * (signal) the out-fence immediately, fence-only, GPU-free. */
    out_sync = make_sync(NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, sc.handle, 1);
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.syncs = (uint64_t)(uintptr_t)&out_sync;
    submit.cmdbuf = 0;
    submit.in_sync_count = 0;
    submit.out_sync_count = 1;
    submit.cmdbuf_size = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_OK,
          "EMPTY SUBMIT resolves immediately");

    /* Verify the out-fence became signalled via SYNCOBJ_QUERY. */
    query_handle = sc.handle;
    memset(&query, 0, sizeof(query));
    query.handles = (uint64_t)(uintptr_t)&query_handle;
    query.points = (uint64_t)(uintptr_t)&query_point;
    query.count_handles = 1;
    query.flags = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, &query) == NTAGX_SHIM_OK, "SYNCOBJ_QUERY");
    check(query_point == 1, "empty submit's out-fence is signalled at point 1");

    /* Teardown. */
    memset(&qd, 0, sizeof(qd));
    qd.queue_id = qc.queue_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, &qd) == NTAGX_SHIM_OK, "QUEUE_DESTROY");

    memset(&vd, 0, sizeof(vd));
    vd.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_DESTROY, &vd) == NTAGX_SHIM_OK, "VM_DESTROY");

    memset(&sd, 0, sizeof(sd));
    sd.handle = sc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY, &sd) == NTAGX_SHIM_OK, "SYNCOBJ_DESTROY");

    ntagx_shim_close(h);
}

/* --- Scenario 2: GET_PARAMS is fake and honors the size clamp ----------- */

static void test_get_params_fake_and_clamp(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_get_params gp;
    struct ntasi_kmd_uapi_params_global expected;
    uint8_t small_buf[16];

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    ntagx_shim_fake_params(&expected);
    /* Sentinel checks: obviously-fake, never a real T8103/G13 value --
     * except gpu_generation, see ntagx_shim.c's ntagx_shim_fake_params()
     * comment ("ONE EXCEPTION, CALLED OUT EXPLICITLY"): honeykrisp's
     * agx_chip_from_params() hard-rejects anything outside {13, 14}, so
     * this shim reports 13 (-> AGX_CHIP_G13G with num_clusters_total=1,
     * this shim's own documented H2 milestone target) -- the minimum
     * change that clears that consumer's gate, not a claim to be real
     * T8103 hardware. */
    check(expected.chip_id == 0xFEEDFACEu, "fake chip_id is the FEEDFACE sentinel");
    check(expected.gpu_revision == 0xFFu, "fake gpu_revision is BCD-invalid 0xFF");
    check(expected.gpu_generation == 13,
          "fake gpu_generation is 13 (G13 family -- the only value honeykrisp's "
          "agx_chip_from_params() accepts that also yields G13G, not a real T8103 fact)");

    memset(small_buf, 0xAA, sizeof(small_buf)); /* poison */
    memset(&gp, 0, sizeof(gp));
    gp.pointer = (uint64_t)(uintptr_t)small_buf;
    gp.size = sizeof(small_buf);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GET_PARAMS, &gp) == NTAGX_SHIM_OK, "GET_PARAMS clamped");
    check(memcmp(small_buf, &expected, sizeof(small_buf)) == 0, "clamped prefix matches fake params");

    ntagx_shim_close(h);
}

/* --- Scenario 3: GEM lifecycle (create/mmap_offset/mmap/munmap/close) --- */

static void test_gem_lifecycle(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_gem_create gc, gc2;
    struct ntasi_kmd_uapi_gem_mmap_offset mo1, mo2;
    struct ntasi_kmd_uapi_gem_mmap mm;
    struct ntasi_kmd_uapi_gem_munmap mu;
    struct ntasi_kmd_uapi_gem_close gcl;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&gc, 0, sizeof(gc));
    gc.size = 65536;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CREATE, &gc) == NTAGX_SHIM_OK, "GEM_CREATE plain");

    /* size == 0 is rejected. */
    memset(&gc2, 0, sizeof(gc2));
    gc2.size = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CREATE, &gc2) == NTAGX_SHIM_ERR_BAD_ARG,
          "GEM_CREATE size=0 -> BAD_ARG");

    /* VM_PRIVATE with an unknown vm_id is rejected. */
    memset(&gc2, 0, sizeof(gc2));
    gc2.size = 4096;
    gc2.flags = NTASI_KMD_UAPI_GEM_VM_PRIVATE;
    gc2.vm_id = 999;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CREATE, &gc2) == NTAGX_SHIM_ERR_NOT_FOUND,
          "GEM_CREATE VM_PRIVATE with unknown vm_id -> NOT_FOUND");

    /* GEM_MMAP_OFFSET returns a nonzero, distinct-per-call fake token. */
    memset(&mo1, 0, sizeof(mo1));
    mo1.handle = gc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET, &mo1) == NTAGX_SHIM_OK, "GEM_MMAP_OFFSET #1");
    check(mo1.offset != 0, "GEM_MMAP_OFFSET returns nonzero fake offset");

    memset(&mo2, 0, sizeof(mo2));
    mo2.handle = gc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET, &mo2) == NTAGX_SHIM_OK, "GEM_MMAP_OFFSET #2");
    check(mo2.offset != mo1.offset, "GEM_MMAP_OFFSET mints a fresh token each call (never cached)");

    /* GEM_MMAP returns the real host allocation address. */
    memset(&mm, 0, sizeof(mm));
    mm.handle = gc.handle;
    mm.fixed_va = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_MMAP, &mm) == NTAGX_SHIM_OK, "GEM_MMAP");
    check(mm.user_va != 0, "GEM_MMAP returns a nonzero host address");
    /* Writable: this is ordinary host memory, not a fake pointer. */
    *(volatile uint8_t *)(uintptr_t)mm.user_va = 0x42;
    check(*(volatile uint8_t *)(uintptr_t)mm.user_va == 0x42, "GEM_MMAP address is real, writable host memory");

    /* GEM_MMAP with an unknown handle -> NOT_FOUND. */
    memset(&mm, 0, sizeof(mm));
    mm.handle = 12345;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_MMAP, &mm) == NTAGX_SHIM_ERR_NOT_FOUND,
          "GEM_MMAP unknown handle -> NOT_FOUND");

    /* GEM_MUNMAP. */
    memset(&mu, 0, sizeof(mu));
    mu.handle = gc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP, &mu) == NTAGX_SHIM_OK, "GEM_MUNMAP");

    /* GEM_CLOSE frees it; a second close on the same handle now fails. */
    memset(&gcl, 0, sizeof(gcl));
    gcl.handle = gc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CLOSE, &gcl) == NTAGX_SHIM_OK, "GEM_CLOSE");
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CLOSE, &gcl) == NTAGX_SHIM_ERR_NOT_FOUND,
          "double GEM_CLOSE -> NOT_FOUND");

    ntagx_shim_close(h);
}

/* --- Scenario 4: VM_BIND validation (unknown handle rejects the whole
 * batch; unknown vm_id) -------------------------------------------------- */

static void test_vm_bind_validation(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_gem_create gc;
    struct ntasi_kmd_uapi_gem_bind_op ops[2];
    struct ntasi_kmd_uapi_vm_bind vb;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");

    memset(&gc, 0, sizeof(gc));
    gc.size = 4096;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_CREATE, &gc) == NTAGX_SHIM_OK, "GEM_CREATE");

    /* Unknown vm_id. */
    memset(&vb, 0, sizeof(vb));
    vb.vm_id = 999;
    vb.num_binds = 1;
    vb.stride = sizeof(ops[0]);
    memset(ops, 0, sizeof(ops));
    ops[0].handle = gc.handle;
    ops[0].flags = NTASI_KMD_UAPI_BIND_WRITE;
    vb.userptr = (uint64_t)(uintptr_t)ops;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_BIND, &vb) == NTAGX_SHIM_ERR_NOT_FOUND,
          "VM_BIND unknown vm_id -> NOT_FOUND");

    /* Known vm_id, but one op references an unknown BO handle -> the whole
     * batch is rejected (validated before anything is applied). */
    vb.vm_id = vc.vm_id;
    ops[0].handle = gc.handle;
    ops[0].flags = NTASI_KMD_UAPI_BIND_WRITE;
    ops[1].handle = 424242; /* unknown */
    ops[1].flags = NTASI_KMD_UAPI_BIND_WRITE;
    vb.num_binds = 2;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_BIND, &vb) == NTAGX_SHIM_ERR_NOT_FOUND,
          "VM_BIND one unknown handle -> NOT_FOUND (whole batch)");

    /* Now a fully valid single-op bind succeeds. */
    vb.num_binds = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_BIND, &vb) == NTAGX_SHIM_OK, "VM_BIND valid op");

    /* UNBIND does not require a valid handle field. */
    memset(ops, 0, sizeof(ops));
    ops[0].flags = NTASI_KMD_UAPI_BIND_UNBIND;
    vb.num_binds = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_BIND, &vb) == NTAGX_SHIM_OK,
          "VM_BIND UNBIND ignores handle field");

    ntagx_shim_close(h);
}

/* --- Scenario 5: QUEUE_CREATE/DESTROY validation ------------------------- */

static void test_queue_lifecycle(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_queue_destroy qd;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");

    memset(&qc, 0, sizeof(qc));
    qc.vm_id = 999; /* unknown */
    qc.priority = NTASI_KMD_UAPI_PRIORITY_LOW;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_ERR_NOT_FOUND,
          "QUEUE_CREATE unknown vm_id -> NOT_FOUND");

    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    qc.priority = 99; /* out of range */
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_ERR_BAD_ARG,
          "QUEUE_CREATE bad priority -> BAD_ARG");

    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    qc.priority = NTASI_KMD_UAPI_PRIORITY_REALTIME;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE valid");

    memset(&qd, 0, sizeof(qd));
    qd.queue_id = 999;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, &qd) == NTAGX_SHIM_ERR_NOT_FOUND,
          "QUEUE_DESTROY unknown -> NOT_FOUND");

    qd.queue_id = qc.queue_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, &qd) == NTAGX_SHIM_OK, "QUEUE_DESTROY valid");

    ntagx_shim_close(h);
}

/* --- Scenario 6: EMPTY submit resolves both a BINARY and a TIMELINE
 * out-sync in the same call ------------------------------------------------ */

static void test_submit_empty_binary_and_timeline(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_syncobj_create sc_bin, sc_tl;
    struct ntasi_kmd_uapi_sync outs[2];
    struct ntasi_kmd_uapi_submit submit;
    struct ntasi_kmd_syncobj_point pt;
    uint32_t waiter;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_store *store;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");
    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE");

    memset(&sc_bin, 0, sizeof(sc_bin)); /* flags=0 -> BINARY, not signaled */
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc_bin) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE binary");

    memset(&sc_tl, 0, sizeof(sc_tl));
    sc_tl.flags = NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc_tl) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE timeline");

    outs[0] = make_sync(NTASI_KMD_UAPI_SYNC_SYNCOBJ, sc_bin.handle, 0);
    outs[1] = make_sync(NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, sc_tl.handle, 7);

    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.syncs = (uint64_t)(uintptr_t)outs;
    submit.in_sync_count = 0;
    submit.out_sync_count = 2;
    submit.cmdbuf_size = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_OK,
          "empty submit, binary+timeline out-syncs");

    store = ntagx_shim_syncobj_store(h);
    check(store != NULL, "syncobj store accessor");

    pt.handle = sc_bin.handle;
    pt.point = 0;
    check(ntasi_kmd_syncobj_wait_begin(store, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin binary out-sync");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "binary out-sync signalled by empty submit");
    ntasi_kmd_syncobj_wait_cancel(store, waiter);

    pt.handle = sc_tl.handle;
    pt.point = 7;
    check(ntasi_kmd_syncobj_wait_begin(store, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin timeline out-sync");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "timeline out-sync signalled at point 7 by empty submit");
    ntasi_kmd_syncobj_wait_cancel(store, waiter);

    ntagx_shim_close(h);
}

/* --- Scenario 7: non-empty submit -> NO_GPU, materializes but never
 * signals; malformed cmdbuf -> BAD_ARG ------------------------------------ */

static void test_submit_nonempty_no_gpu(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_syncobj_create sc_tl;
    struct ntasi_kmd_uapi_sync out_sync;
    struct ntasi_kmd_uapi_submit submit;
    struct ntasi_kmd_uapi_cmd_header hdr;
    uint8_t cmdbuf[sizeof(hdr)];
    uint64_t submitted, signaled;
    struct ntasi_kmd_uapi_syncobj_timeline_array query;
    uint32_t qhandle;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");
    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE");

    memset(&sc_tl, 0, sizeof(sc_tl));
    sc_tl.flags = NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc_tl) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE timeline");

    memset(&hdr, 0, sizeof(hdr));
    hdr.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    hdr.size = 0;
    hdr.vdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    hdr.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    memcpy(cmdbuf, &hdr, sizeof(hdr));

    out_sync = make_sync(NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, sc_tl.handle, 3);
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.syncs = (uint64_t)(uintptr_t)&out_sync;
    submit.out_sync_count = 1;
    submit.cmdbuf = (uint64_t)(uintptr_t)cmdbuf;
    submit.cmdbuf_size = (uint32_t)sizeof(cmdbuf);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_NO_GPU,
          "well-formed non-empty submit -> NO_GPU");

    /* The out-fence was MATERIALIZED (submitted) but not SIGNALED. */
    qhandle = sc_tl.handle;
    memset(&query, 0, sizeof(query));
    query.handles = (uint64_t)(uintptr_t)&qhandle;
    query.points = (uint64_t)(uintptr_t)&submitted;
    query.count_handles = 1;
    query.flags = NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, &query) == NTAGX_SHIM_OK,
          "QUERY last-submitted after NO_GPU submit");
    check(submitted == 3, "NO_GPU submit still materializes its out-fence at point 3");

    query.points = (uint64_t)(uintptr_t)&signaled;
    query.flags = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, &query) == NTAGX_SHIM_OK,
          "QUERY last-signaled after NO_GPU submit");
    check(signaled == 0, "NO_GPU submit's out-fence is NOT signalled -- there is no GPU to complete it");

    /* Malformed cmdbuf: bad cmd_type. */
    hdr.cmd_type = 99;
    memcpy(cmdbuf, &hdr, sizeof(hdr));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_BAD_ARG,
          "submit with bad cmd_type -> BAD_ARG");

    /* Malformed cmdbuf: header claims more payload than the buffer holds. */
    hdr.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    hdr.size = 0xFFFF; /* far beyond cmdbuf_size */
    memcpy(cmdbuf, &hdr, sizeof(hdr));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_BAD_ARG,
          "submit with cmd_header.size overflowing cmdbuf -> BAD_ARG");

    /* Truncated header (buffer smaller than one cmd_header). */
    submit.cmdbuf_size = 2;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_BAD_ARG,
          "submit with truncated cmd_header -> BAD_ARG");

    ntagx_shim_close(h);
}

/* --- Scenario 8: SUBMIT header/sync-array validation --------------------- */

static void test_submit_validation(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_submit submit;
    struct ntasi_kmd_uapi_sync bad_sync;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");
    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");
    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE");

    /* Unknown queue_id. */
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = 999;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_NOT_FOUND,
          "SUBMIT unknown queue_id -> NOT_FOUND");

    /* flags must be MBZ. */
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.flags = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_BAD_ARG,
          "SUBMIT flags != 0 -> BAD_ARG");

    /* Sync array references an unknown syncobj handle. */
    bad_sync = make_sync(NTASI_KMD_UAPI_SYNC_SYNCOBJ, 424242, 0);
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.syncs = (uint64_t)(uintptr_t)&bad_sync;
    submit.out_sync_count = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_NOT_FOUND,
          "SUBMIT out-sync references unknown handle -> NOT_FOUND");

    /* Sync array with a nonzero count but NULL syncs pointer. */
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.out_sync_count = 1;
    submit.syncs = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_BAD_ARG,
          "SUBMIT nonzero sync count with NULL syncs -> BAD_ARG");

    ntagx_shim_close(h);
}

/* --- Scenario 9: binary syncobj signal/reset/wait ------------------------ */

static void test_syncobj_binary_signal_reset_wait(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_syncobj_create sc;
    struct ntasi_kmd_uapi_syncobj_array arr;
    struct ntasi_kmd_uapi_syncobj_wait wait;
    uint32_t handle;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&sc, 0, sizeof(sc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_OK, "SYNCOBJ_CREATE binary");
    handle = sc.handle;

    memset(&wait, 0, sizeof(wait));
    wait.handles = (uint64_t)(uintptr_t)&handle;
    wait.count_handles = 1;
    wait.timeout_nsec = INT64_MAX;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_ERR_WOULD_BLOCK,
          "SYNCOBJ_WAIT before signal -> WOULD_BLOCK");

    memset(&arr, 0, sizeof(arr));
    arr.handles = (uint64_t)(uintptr_t)&handle;
    arr.count_handles = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, &arr) == NTAGX_SHIM_OK, "SYNCOBJ_SIGNAL");

    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_OK,
          "SYNCOBJ_WAIT after signal -> OK");
    check(wait.first_signaled == 0, "first_signaled reports index 0");

    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET, &arr) == NTAGX_SHIM_OK, "SYNCOBJ_RESET");
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_ERR_WOULD_BLOCK,
          "SYNCOBJ_WAIT after reset -> WOULD_BLOCK again");

    /* SIGNAL/RESET/WAIT on an unknown handle. */
    handle = 424242;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, &arr) == NTAGX_SHIM_ERR_NOT_FOUND,
          "SYNCOBJ_SIGNAL unknown handle -> NOT_FOUND");

    ntagx_shim_close(h);
}

/* --- Scenario 10: SYNCOBJ_CREATE kind selection + wrong-kind rejection -- */

static void test_syncobj_create_kind_selection(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_syncobj_create sc;
    struct ntasi_kmd_uapi_syncobj_timeline_array qtl;
    uint32_t handle;
    uint64_t point;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    /* Default (no TIMELINE bit): BINARY. QUERY (a TIMELINE-only op) must
     * reject it as the wrong kind. */
    memset(&sc, 0, sizeof(sc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE default -> binary");
    handle = sc.handle;
    memset(&qtl, 0, sizeof(qtl));
    qtl.handles = (uint64_t)(uintptr_t)&handle;
    qtl.points = (uint64_t)(uintptr_t)&point;
    qtl.count_handles = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, &qtl) == NTAGX_SHIM_ERR_BAD_ARG,
          "SYNCOBJ_QUERY on a binary handle -> BAD_ARG (wrong kind)");

    /* CREATE_SIGNALED + the TIMELINE bit together is rejected by
     * kmd-syncobj-core itself (CREATE_SIGNALED is BINARY-only). */
    memset(&sc, 0, sizeof(sc));
    sc.flags = NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE | NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_ERR_BAD_ARG,
          "SYNCOBJ_CREATE timeline+signaled -> BAD_ARG");

    /* An unknown flag bit is rejected. */
    memset(&sc, 0, sizeof(sc));
    sc.flags = 0x80000000u;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_ERR_BAD_ARG,
          "SYNCOBJ_CREATE unknown flag bit -> BAD_ARG");

    ntagx_shim_close(h);
}

/* --- Scenario 11: SYNCOBJ_TRANSFER, direct and deferred ------------------ */

static void test_syncobj_transfer(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_syncobj_create src_sc, dst_sc;
    struct ntasi_kmd_uapi_syncobj_array arr;
    struct ntasi_kmd_uapi_syncobj_transfer xfer;
    struct ntasi_kmd_uapi_syncobj_wait wait;
    uint32_t h_arr;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    /* Direct: source already signaled -> destination signaled immediately. */
    memset(&src_sc, 0, sizeof(src_sc));
    src_sc.flags = NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &src_sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE src (pre-signaled)");
    memset(&dst_sc, 0, sizeof(dst_sc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &dst_sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE dst");

    memset(&xfer, 0, sizeof(xfer));
    xfer.src_handle = src_sc.handle;
    xfer.dst_handle = dst_sc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER, &xfer) == NTAGX_SHIM_OK,
          "SYNCOBJ_TRANSFER direct");

    h_arr = dst_sc.handle;
    memset(&wait, 0, sizeof(wait));
    wait.handles = (uint64_t)(uintptr_t)&h_arr;
    wait.count_handles = 1;
    wait.timeout_nsec = INT64_MAX;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_OK,
          "dst signalled immediately by direct transfer");

    /* Deferred: transfer registered before the source signals; only
     * resolves once the source is later signaled. */
    memset(&src_sc, 0, sizeof(src_sc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &src_sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE src (unsignaled)");
    memset(&dst_sc, 0, sizeof(dst_sc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &dst_sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE dst #2");

    memset(&xfer, 0, sizeof(xfer));
    xfer.src_handle = src_sc.handle;
    xfer.dst_handle = dst_sc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER, &xfer) == NTAGX_SHIM_OK,
          "SYNCOBJ_TRANSFER deferred (src not yet signaled)");

    h_arr = dst_sc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_ERR_WOULD_BLOCK,
          "dst still unsignaled before src signals");

    memset(&arr, 0, sizeof(arr));
    h_arr = src_sc.handle;
    arr.handles = (uint64_t)(uintptr_t)&h_arr;
    arr.count_handles = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, &arr) == NTAGX_SHIM_OK, "signal src");

    h_arr = dst_sc.handle;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_OK,
          "dst resolves once src signals (deferred transfer)");

    ntagx_shim_close(h);
}

/* --- Scenario 12: wait-before-signal ordering purely through the ioctl
 * surface -- materialize via a non-empty (NO_GPU) SUBMIT, WAIT_FOR_SUBMIT
 * observes PENDING not ENOENT, then a manual TIMELINE_SIGNAL completes it -- */

static void test_wait_before_signal_via_ioctl(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_syncobj_create sc;
    struct ntasi_kmd_uapi_syncobj_timeline_wait twait;
    struct ntasi_kmd_uapi_syncobj_timeline_array tsig;
    uint32_t handle;
    uint64_t point;
    struct ntasi_kmd_uapi_cmd_header hdr;
    uint8_t cmdbuf[sizeof(hdr)];
    struct ntasi_kmd_uapi_sync out_sync;
    struct ntasi_kmd_uapi_submit submit;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");
    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE");

    memset(&sc, 0, sizeof(sc));
    sc.flags = NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE timeline");
    handle = sc.handle;

    /* 1. Before ANY submit: WAIT_FOR_SUBMIT wait on point 1 is legal and
     * PENDING (never blocks in this shim -> WOULD_BLOCK), not ENOENT. */
    memset(&twait, 0, sizeof(twait));
    twait.handles = (uint64_t)(uintptr_t)&handle;
    twait.points = (uint64_t)(uintptr_t)&point;
    twait.count_handles = 1;
    twait.timeout_nsec = INT64_MAX;
    twait.flags = NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    point = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, &twait) ==
              NTAGX_SHIM_ERR_WOULD_BLOCK,
          "WAIT_FOR_SUBMIT before any submit -> WOULD_BLOCK, not ENOENT");

    /* 2. The SAME wait WITHOUT WAIT_FOR_SUBMIT on an unmaterialized point
     * fails immediately with WAIT_ENOENT. */
    twait.flags = 0;
    point = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, &twait) ==
              NTAGX_SHIM_ERR_WAIT_ENOENT,
          "wait without WAIT_FOR_SUBMIT on unsubmitted point -> WAIT_ENOENT");

    /* 3. Materialize point 1 via a well-formed non-empty (NO_GPU) SUBMIT. */
    memset(&hdr, 0, sizeof(hdr));
    hdr.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    hdr.vdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    hdr.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    memcpy(cmdbuf, &hdr, sizeof(hdr));
    out_sync = make_sync(NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, handle, 1);
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.syncs = (uint64_t)(uintptr_t)&out_sync;
    submit.out_sync_count = 1;
    submit.cmdbuf = (uint64_t)(uintptr_t)cmdbuf;
    submit.cmdbuf_size = (uint32_t)sizeof(cmdbuf);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_NO_GPU,
          "non-empty submit materializes point 1, returns NO_GPU");

    /* 4. Now materialized but not signaled: WAIT_FOR_SUBMIT is PENDING
     * (WOULD_BLOCK); without it, it is ALSO no longer ENOENT (materialized
     * counts regardless of the flag) -- just still unsatisfied. */
    twait.flags = NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    point = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, &twait) ==
              NTAGX_SHIM_ERR_WOULD_BLOCK,
          "materialized-not-signaled, WAIT_FOR_SUBMIT -> still WOULD_BLOCK");
    twait.flags = 0;
    point = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, &twait) ==
              NTAGX_SHIM_ERR_WOULD_BLOCK,
          "materialized-not-signaled, no WAIT_FOR_SUBMIT -> WOULD_BLOCK (no longer ENOENT)");

    /* 5. Manual TIMELINE_SIGNAL (standing in for a GPU completion IRQ this
     * shim does not have) completes point 1. */
    memset(&tsig, 0, sizeof(tsig));
    tsig.handles = (uint64_t)(uintptr_t)&handle;
    tsig.points = (uint64_t)(uintptr_t)&point;
    tsig.count_handles = 1;
    point = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &tsig) == NTAGX_SHIM_OK,
          "manual SYNCOBJ_TIMELINE_SIGNAL completes point 1");

    /* 6. Now the wait is satisfied. */
    point = 1;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, &twait) == NTAGX_SHIM_OK,
          "wait now SATISFIED after manual signal");
    check(twait.first_signaled == 0, "first_signaled index 0");

    ntagx_shim_close(h);
}

/* --- Scenario 13: SYNCOBJ_QUERY distinguishes last-submitted vs
 * last-signaled ------------------------------------------------------------ */

static void test_syncobj_query_submitted_vs_signaled(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_queue_create qc;
    struct ntasi_kmd_uapi_syncobj_create sc;
    struct ntasi_kmd_uapi_cmd_header hdr;
    uint8_t cmdbuf[sizeof(hdr)];
    struct ntasi_kmd_uapi_sync out_sync;
    struct ntasi_kmd_uapi_submit submit;
    struct ntasi_kmd_uapi_syncobj_timeline_array q;
    uint32_t handle;
    uint64_t value;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");
    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK, "VM_CREATE");
    memset(&qc, 0, sizeof(qc));
    qc.vm_id = vc.vm_id;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, &qc) == NTAGX_SHIM_OK, "QUEUE_CREATE");
    memset(&sc, 0, sizeof(sc));
    sc.flags = NTAGX_SHIM_SYNCOBJ_CREATE_TIMELINE;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_OK,
          "SYNCOBJ_CREATE timeline");
    handle = sc.handle;

    memset(&hdr, 0, sizeof(hdr));
    hdr.cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    hdr.vdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    hdr.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    memcpy(cmdbuf, &hdr, sizeof(hdr));
    out_sync = make_sync(NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, handle, 9);
    memset(&submit, 0, sizeof(submit));
    submit.queue_id = qc.queue_id;
    submit.syncs = (uint64_t)(uintptr_t)&out_sync;
    submit.out_sync_count = 1;
    submit.cmdbuf = (uint64_t)(uintptr_t)cmdbuf;
    submit.cmdbuf_size = (uint32_t)sizeof(cmdbuf);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SUBMIT, &submit) == NTAGX_SHIM_ERR_NO_GPU,
          "non-empty submit materializes point 9");

    memset(&q, 0, sizeof(q));
    q.handles = (uint64_t)(uintptr_t)&handle;
    q.points = (uint64_t)(uintptr_t)&value;
    q.count_handles = 1;

    q.flags = NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, &q) == NTAGX_SHIM_OK, "QUERY last-submitted");
    check(value == 9, "last-submitted == 9 (materialized)");

    q.flags = 0;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, &q) == NTAGX_SHIM_OK, "QUERY last-signaled");
    check(value == 0, "last-signaled == 0 (never completed -- no GPU)");

    ntagx_shim_close(h);
}

/* --- Scenario 14: SYNCOBJ_WAIT/TIMELINE_WAIT timeout via the logical
 * clock (ntasi_kmd_syncobj_advance, exactly like kmd-syncobj-core's own
 * test suite) ---------------------------------------------------------- */

static void test_syncobj_wait_timeout(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_syncobj_create sc;
    struct ntasi_kmd_uapi_syncobj_wait wait;
    struct ntasi_kmd_syncobj_store *store;
    uint32_t handle;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");
    memset(&sc, 0, sizeof(sc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, &sc) == NTAGX_SHIM_OK, "SYNCOBJ_CREATE");
    handle = sc.handle;

    store = ntagx_shim_syncobj_store(h);
    check(store != NULL, "syncobj store accessor");

    memset(&wait, 0, sizeof(wait));
    wait.handles = (uint64_t)(uintptr_t)&handle;
    wait.count_handles = 1;
    wait.timeout_nsec = 5; /* an absolute tick on kmd-syncobj-core's logical clock */
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_ERR_WOULD_BLOCK,
          "before the deadline tick -> WOULD_BLOCK");

    ntasi_kmd_syncobj_advance(store, 10);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_ERR_TIMEOUT,
          "after the deadline tick, still unsatisfied -> TIMEOUT");

    /* NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE never times out, even far in the
     * "future". */
    wait.timeout_nsec = INT64_MAX;
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, &wait) == NTAGX_SHIM_ERR_WOULD_BLOCK,
          "INT64_MAX timeout maps to infinite -> WOULD_BLOCK, never TIMEOUT");

    ntagx_shim_close(h);
}

/* --- Scenario 15: table exhaustion (VM/BO/queue) -------------------------- */

static void test_table_exhaustion(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    uint32_t i;

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    for (i = 0; i < NTAGX_SHIM_MAX_VMS; i++) {
        memset(&vc, 0, sizeof(vc));
        check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_OK,
              "VM_CREATE fills the table");
    }
    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_ERR_NO_SPACE,
          "VM_CREATE beyond NTAGX_SHIM_MAX_VMS -> NO_SPACE");

    ntagx_shim_close(h);
}

/* --- Scenario 16: bad handle / bad cmd / unknown ioctl error paths ------- */

static void test_error_paths(void)
{
    struct ntagx_shim_device dev;
    ntagx_shim_handle_t h;
    struct ntasi_kmd_uapi_vm_create vc;
    struct ntasi_kmd_uapi_get_time gt;

    /* Bad handle: NULL. */
    memset(&vc, 0, sizeof(vc));
    check(ntagx_shim_ioctl(NULL, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_ERR_BAD_HANDLE,
          "ioctl on NULL handle -> BAD_HANDLE");

    /* Bad handle: never opened (all-zero device -- open flag is false). */
    memset(&dev, 0, sizeof(dev));
    check(ntagx_shim_ioctl(&dev, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_ERR_BAD_HANDLE,
          "ioctl on a never-opened device -> BAD_HANDLE");

    check(ntagx_shim_open(&dev, &h) == NTAGX_SHIM_OK, "open");

    /* Bad cmd: not one of kmd-uapi-core's pinned literals at all. */
    check(ntagx_shim_ioctl(h, 0x12345678u, &vc) == NTAGX_SHIM_ERR_BAD_CMD,
          "garbage cmd value -> BAD_CMD");

    /* Unknown ioctl: a real pinned literal this shim deliberately does not
     * implement (GET_TIME, GEM_BIND_OBJECT). */
    memset(&gt, 0, sizeof(gt));
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GET_TIME, &gt) == NTAGX_SHIM_ERR_UNKNOWN_IOCTL,
          "GET_TIME (recognized but unimplemented) -> UNKNOWN_IOCTL");

    {
        struct ntasi_kmd_uapi_gem_bind_object bo;

        memset(&bo, 0, sizeof(bo));
        check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT, &bo) == NTAGX_SHIM_ERR_UNKNOWN_IOCTL,
              "GEM_BIND_OBJECT (recognized but unimplemented) -> UNKNOWN_IOCTL");
    }

    /* NULL arg on an otherwise-valid cmd. */
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, NULL) == NTAGX_SHIM_ERR_BAD_ARG,
          "NULL arg -> BAD_ARG");

    /* Bad handle: after close. */
    ntagx_shim_close(h);
    check(ntagx_shim_ioctl(h, NTASI_KMD_UAPI_IOCTL_VM_CREATE, &vc) == NTAGX_SHIM_ERR_BAD_HANDLE,
          "ioctl after close -> BAD_HANDLE");

    /* ntagx_shim_close() is safe to call again (no-op). */
    ntagx_shim_close(h);
    ntagx_shim_close(NULL);
}

int main(void)
{
    test_full_lifecycle_empty_submit();
    test_get_params_fake_and_clamp();
    test_gem_lifecycle();
    test_vm_bind_validation();
    test_queue_lifecycle();
    test_submit_empty_binary_and_timeline();
    test_submit_nonempty_no_gpu();
    test_submit_validation();
    test_syncobj_binary_signal_reset_wait();
    test_syncobj_create_kind_selection();
    test_syncobj_transfer();
    test_wait_before_signal_via_ioctl();
    test_syncobj_query_submitted_vs_signaled();
    test_syncobj_wait_timeout();
    test_table_exhaustion();
    test_error_paths();

    printf("ntagx-shim: full lifecycle (open/GET_PARAMS/VM/GEM/QUEUE/EMPTY "
           "SUBMIT/syncobj wait-before-signal/teardown) + error paths (bad "
           "handle, bad cmd, unknown ioctl, non-empty submit) passed\n");
    return 0;
}
