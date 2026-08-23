/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "kmd_syncobj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("kmd-syncobj: FAIL: %s\n", what);
        exit(1);
    }
}

/* --- Scenario 1: binary signal/wait/reset ------------------------------ */

static void test_binary_signal_wait_reset(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h, waiter;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create binary");

    pt.handle = h;
    pt.point = 0;

    /* Freshly created, unsignaled: a wait must block, never error. */
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin unsignaled binary");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "unsignaled binary -> PENDING");

    /* Signal after the wait was already enqueued; poll must now see it. */
    check(ntasi_kmd_syncobj_signal(&s, h) == NTASI_KMD_SYNCOBJ_OK, "signal binary");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll after signal");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "signaled binary -> SATISFIED");

    /* A fresh wait registered AFTER signal must be immediately satisfied. */
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin signaled binary");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "already-signaled binary -> SATISFIED immediately");

    /* Reset drops it back to unsignaled. */
    check(ntasi_kmd_syncobj_reset(&s, h) == NTASI_KMD_SYNCOBJ_OK, "reset binary");
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin after reset");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "reset binary -> PENDING again");
}

/* --- Scenario 2: timeline monotonic wait -------------------------------- */

static void test_timeline_monotonic_wait(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h, w5, w3;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create timeline");

    /* wait(5) registered while the timeline is still at 0; must be legal
     * (WAIT_FOR_SUBMIT) and PENDING, not ENOENT, since we submit(5) first. */
    check(ntasi_kmd_syncobj_submit(&s, h, 5) == NTASI_KMD_SYNCOBJ_OK, "submit point 5");

    pt.handle = h;
    pt.point = 5;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &w5, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin point 5");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "point 5 materialized-not-signaled -> PENDING");

    /* wait(3) must also be PENDING: the point-value monotonic rule says a
     * wait for N is satisfied only once the timeline reaches >= N, and the
     * timeline hasn't signaled anything yet (submit() only materializes). */
    pt.point = 3;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &w3, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin point 3");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "point 3 not yet reached -> PENDING");

    /* Signal to 3: wait(3) releases, wait(5) must NOT (monotonic: 3 < 5). */
    check(ntasi_kmd_syncobj_timeline_signal(&s, h, 3) == NTASI_KMD_SYNCOBJ_OK, "signal point 3");
    check(ntasi_kmd_syncobj_wait_poll(&s, w3, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll w3 @3");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "wait(3) satisfied once point==3");
    check(ntasi_kmd_syncobj_wait_poll(&s, w5, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll w5 @3");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "wait(5) still blocked at point 3 (3 < 5)");
    check(ntasi_kmd_syncobj_query(&s, h, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query @3");
    check(v == 3, "query reflects signaled point 3");

    /* Signal to 5: wait(5) now releases too. */
    check(ntasi_kmd_syncobj_timeline_signal(&s, h, 5) == NTASI_KMD_SYNCOBJ_OK, "signal point 5");
    check(ntasi_kmd_syncobj_wait_poll(&s, w5, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll w5 @5");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "wait(5) satisfied once point>=5");

    /* A wait for a point already passed (2 < 5) must be immediately
     * satisfied -- monotonic, never re-blocks going "backwards". */
    pt.point = 2;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &w3, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin point 2 (already passed)");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "point 2 <= signaled 5 -> SATISFIED immediately");

    /* Point 0 is always trivially satisfied (VERIFIED no-op convention,
     * vk_drm_syncobj.c:307-312), even on a brand-new timeline. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create second timeline");
    pt.handle = h;
    pt.point = 0;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &w3, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin point 0");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "point 0 always satisfied");
}

/* --- Scenario 3: WAIT_ALL vs WAIT_ANY ----------------------------------- */

static void test_wait_all_vs_any(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t ha, hb, w_any, w_all;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pts[2];
    uint32_t first;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &ha) == NTASI_KMD_SYNCOBJ_OK,
          "create A");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &hb) == NTASI_KMD_SYNCOBJ_OK,
          "create B");

    pts[0].handle = ha;
    pts[0].point = 0;
    pts[1].handle = hb;
    pts[1].point = 0;

    /* Register both an ANY-wait and an ALL-wait before anything is signaled. */
    check(ntasi_kmd_syncobj_wait_begin(&s, pts, 2, 0 /* no WAIT_ALL -> ANY */,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &w_any, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin ANY");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "ANY: neither signaled -> PENDING");

    check(ntasi_kmd_syncobj_wait_begin(&s, pts, 2, NTASI_KMD_SYNCOBJ_WAIT_ALL,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &w_all, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin ALL");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "ALL: neither signaled -> PENDING");

    /* Signal only A: ANY must release (first_index == 0, A), ALL must not. */
    check(ntasi_kmd_syncobj_signal(&s, ha) == NTASI_KMD_SYNCOBJ_OK, "signal A");

    check(ntasi_kmd_syncobj_wait_poll(&s, w_any, &r, &first) == NTASI_KMD_SYNCOBJ_OK, "poll ANY");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "ANY: A signaled -> SATISFIED");
    check(first == 0, "ANY: first_signaled is index of A");

    check(ntasi_kmd_syncobj_wait_poll(&s, w_all, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll ALL");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "ALL: only A signaled -> still PENDING");

    /* Signal B too: ALL now releases. */
    check(ntasi_kmd_syncobj_signal(&s, hb) == NTASI_KMD_SYNCOBJ_OK, "signal B");
    check(ntasi_kmd_syncobj_wait_poll(&s, w_all, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll ALL @both");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "ALL: both signaled -> SATISFIED");
}

/* --- Scenario 4: wait-before-signal / WAIT_FOR_SUBMIT ------------------- */

static void test_wait_before_signal(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h, waiter;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create timeline");

    pt.handle = h;
    pt.point = 10;

    /* Without WAIT_FOR_SUBMIT, waiting on a point nobody has promised yet
     * fails immediately (ENOENT), matching "block until it *materializes*"
     * -- i.e. it does NOT block if we refused to wait for materialization. */
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin no WAIT_FOR_SUBMIT, unsubmitted point");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_ENOENT, "unsubmitted point without WAIT_FOR_SUBMIT -> ENOENT");

    /* With WAIT_FOR_SUBMIT, the SAME wait is registered (enqueued) BEFORE
     * any submission exists for point 10, and must simply block. */
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin WAIT_FOR_SUBMIT, unsubmitted point");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "WAIT_FOR_SUBMIT on unsubmitted point -> PENDING");

    /* The submitting submission now resolves: point 10 MATERIALIZES (a
     * promise exists) but has not yet SIGNALED. The waiter, already
     * enqueued, must stay pending through this intermediate state -- this
     * is the exact gap "materializes then signals" describes. */
    check(ntasi_kmd_syncobj_submit(&s, h, 10) == NTASI_KMD_SYNCOBJ_OK, "submit point 10");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll after materialize");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "materialized but not signaled -> still PENDING");

    /* Now the GPU completion happens: timeline_signal actually completes
     * it, and the long-enqueued waiter is finally released. */
    check(ntasi_kmd_syncobj_timeline_signal(&s, h, 10) == NTASI_KMD_SYNCOBJ_OK, "signal point 10");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll after signal");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "wait-before-signal waiter released once signaled");
}

static void test_wait_available_materialization(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_point point;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    enum ntasi_kmd_syncobj_wait_result result;
    uint32_t timeline = 0, binary = 0, waiter = 0;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &timeline) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create WAIT_AVAILABLE timeline");
    point = (struct ntasi_kmd_syncobj_point){timeline, 5};
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE,
              NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &result,
              NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_PENDING,
          "unsubmitted timeline payload is not available");
    check(ntasi_kmd_syncobj_submit(&s, timeline, 5) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_wait_poll(&s, waiter, &result, NULL) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED &&
              s.objects[timeline - 1u].signaled_point == 0,
          "timeline materialization satisfies AVAILABLE before signal");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);

    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_BINARY, 0, &binary) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create WAIT_AVAILABLE binary");
    point = (struct ntasi_kmd_syncobj_point){binary, 0};
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE,
              NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &result,
              NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_PENDING,
          "empty binary payload is not available");
    check(ntasi_kmd_syncobj_destroy(&s, binary) ==
              NTASI_KMD_SYNCOBJ_ERR_BUSY,
          "pending wait prevents numeric handle reuse");
    output = (struct ntasi_kmd_syncobj_output){
        NTASI_KMD_SYNCOBJ_BINARY, binary, 0};
    check(ntasi_kmd_syncobj_output_prepare(
              &s, &output, 1, &transaction) == NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &transaction) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&transaction) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_wait_poll(&s, waiter, &result, NULL) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED &&
              !s.objects[binary - 1u].binary_signaled,
          "binary payload attachment satisfies AVAILABLE before signal");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);
    check(ntasi_kmd_syncobj_output_signal_many(&s, &output, 1) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_destroy(&s, binary) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "terminal wait and output release permit destroy");
}

/* --- Scenario 5: transfer ------------------------------------------------ */

static void test_transfer_direct(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t src, dst;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &src) == NTASI_KMD_SYNCOBJ_OK,
          "create src");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &dst) == NTASI_KMD_SYNCOBJ_OK,
          "create dst");

    /* src already signaled at src_point when transfer happens: dst becomes
     * signaled immediately (transfer copies the point). */
    check(ntasi_kmd_syncobj_timeline_signal(&s, src, 5) == NTASI_KMD_SYNCOBJ_OK, "signal src to 5");
    check(ntasi_kmd_syncobj_transfer(&s, dst, 3, src, 5, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer src@5 -> dst@3");
    check(ntasi_kmd_syncobj_query(&s, dst, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query dst");
    check(v == 3, "transfer of an already-satisfied point resolves dst immediately");
}

static void test_transfer_deferred_and_chain(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t src, mid, dst, waiter;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &src) == NTASI_KMD_SYNCOBJ_OK,
          "create src");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &mid) == NTASI_KMD_SYNCOBJ_OK,
          "create mid (models the per-queue timeline)");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &dst) == NTASI_KMD_SYNCOBJ_OK,
          "create dst (models an out-fence)");

    /* Replicates hk_queue.c:45-77 queue_submit_empty(): a wait fence is
     * transferred into the queue timeline, and the queue timeline is
     * transferred into an out-fence -- BEFORE the wait fence has actually
     * signaled. Neither transfer can resolve yet. */
    check(ntasi_kmd_syncobj_transfer(&s, mid, 1, src, 7, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer wait(src@7) -> queue timeline(mid@1)");
    check(ntasi_kmd_syncobj_transfer(&s, dst, 1, mid, 1, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer queue timeline(mid@1) -> out-fence(dst@1)");

    check(ntasi_kmd_syncobj_query(&s, dst, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query dst before resolve");
    check(v == 0, "out-fence not yet signaled: chain unresolved");

    /* A waiter on the out-fence, registered while the chain is still
     * unresolved (WAIT_FOR_SUBMIT since dst@1 IS materialized by the
     * transfer above, even though not yet signaled). */
    pt.handle = dst;
    pt.point = 1;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin on out-fence, chain unresolved");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "out-fence wait PENDING while chain unresolved");

    /* The ORIGINAL wait dependency finally signals. This must cascade
     * through BOTH transfer hops in one step: src -> mid -> dst. */
    check(ntasi_kmd_syncobj_timeline_signal(&s, src, 7) == NTASI_KMD_SYNCOBJ_OK, "signal src to 7");

    check(ntasi_kmd_syncobj_query(&s, mid, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query mid after cascade");
    check(v == 1, "queue timeline resolved by cascade");
    check(ntasi_kmd_syncobj_query(&s, dst, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query dst after cascade");
    check(v == 1, "out-fence resolved transitively through the 2-hop chain");

    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll out-fence waiter after cascade");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "out-fence waiter released by the 2-hop cascade");
}

/* --- Scenario 6: query (signaled vs last-submitted) --------------------- */

static void test_query(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h, hb;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create timeline");

    check(ntasi_kmd_syncobj_timeline_signal(&s, h, 4) == NTASI_KMD_SYNCOBJ_OK, "signal 4");
    check(ntasi_kmd_syncobj_submit(&s, h, 9) == NTASI_KMD_SYNCOBJ_OK, "submit (materialize) 9");

    check(ntasi_kmd_syncobj_query(&s, h, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query signaled");
    check(v == 4, "query flags=0 reports last SIGNALED point");
    check(ntasi_kmd_syncobj_query(&s, h, NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED, &v) ==
              NTASI_KMD_SYNCOBJ_OK,
          "query last-submitted");
    check(v == 9, "query LAST_SUBMITTED reports the materialized-not-yet-signaled point");

    /* query is a TIMELINE-only op. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &hb) == NTASI_KMD_SYNCOBJ_OK,
          "create binary");
    check(ntasi_kmd_syncobj_query(&s, hb, 0, &v) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "query on binary handle rejected");
}

/* --- Scenario 7: the exact hk per-queue-timeline init idiom -------------
 * hk_queue.c:976 drmSyncobjCreate(fd, 0, &syncobj); hk_queue.c:985-990
 * drmSyncobjTimelineSignal(fd, &syncobj, &initial_value=1, 1); i.e. a fresh
 * per-queue timeline is pre-signaled to 1 right after creation, and every
 * real submission afterward signals ++timeline_value (hk_queue.c:805-809). */

static void test_queue_timeline_idiom(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t q;
    uint64_t v, timeline_value = 1;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &q) == NTASI_KMD_SYNCOBJ_OK,
          "create queue timeline");
    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "pre-signal queue timeline to 1");
    check(ntasi_kmd_syncobj_query(&s, q, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query fresh queue timeline");
    check(v == 1, "queue timeline pre-signaled to 1 at init");

    /* Three submissions, each incrementing the timeline value and signaling
     * it -- exactly hk_queue.c's ++queue->drm.timeline_value pattern. */
    for (int i = 0; i < 3; i++) {
        timeline_value++;
        check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
              "submission signal");
    }
    check(ntasi_kmd_syncobj_query(&s, q, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query after 3 submits");
    check(v == 4, "queue timeline monotonically reached 4 (1 pre-signal + 3 submits)");

    /* hk_queue.c:899-904's AGX_DBG_SYNC debug wait: WAIT_FOR_SUBMIT +
     * WAIT_ALL on a single handle, waiting for the queue to reach the value
     * of the submission just made. */
    struct ntasi_kmd_syncobj_point pt = {.handle = q, .point = 4};
    uint32_t waiter;
    enum ntasi_kmd_syncobj_wait_result r;

    check(ntasi_kmd_syncobj_wait_begin(
              &s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_ALL | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
              NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "AGX_DBG_SYNC-style debug wait");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "debug wait for already-reached value -> SATISFIED");
}

/* --- Scenario 8: timeout -------------------------------------------------- */

static void test_timeout(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h, w_finite, w_infinite;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create binary");

    pt.handle = h;
    pt.point = 0;

    uint64_t now = ntasi_kmd_syncobj_clock(&s);

    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, now + 5, &w_finite, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin finite deadline");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "not yet at deadline -> PENDING");

    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
                                        &w_infinite, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin infinite deadline");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "infinite deadline -> PENDING (unsignaled)");

    /* Advance the logical clock past the finite deadline without signaling
     * anything -- pure event-sequence time, no real sleep. */
    ntasi_kmd_syncobj_advance(&s, 10);

    check(ntasi_kmd_syncobj_wait_poll(&s, w_finite, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll finite after advance");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_TIMEOUT, "finite deadline passed, unsignaled -> TIMEOUT");

    check(ntasi_kmd_syncobj_wait_poll(&s, w_infinite, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll infinite after advance");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "infinite deadline never times out -> still PENDING");

    /* Signaling still releases a timed-out-looking wait if polled again
     * before it was ever declared TIMEOUT by a caller acting on it -- the
     * model has no side effect from returning TIMEOUT once. */
    check(ntasi_kmd_syncobj_signal(&s, h) == NTASI_KMD_SYNCOBJ_OK, "late signal");
    check(ntasi_kmd_syncobj_wait_poll(&s, w_finite, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll finite after late signal");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "SATISFIED wins over an already-passed deadline");
}

/* --- Scenario 9: structural/argument errors ------------------------------ */

static void test_structural_errors(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h, hb, dummy;
    uint64_t v;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);

    /* Bad handles. */
    check(ntasi_kmd_syncobj_destroy(&s, 12345) == NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND,
          "destroy unknown handle");
    check(ntasi_kmd_syncobj_signal(&s, 1) == NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND,
          "signal never-created handle");

    /* CREATE_SIGNALED is only valid for BINARY. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE,
                                    NTASI_KMD_SYNCOBJ_CREATE_SIGNALED,
                                    &dummy) == NTASI_KMD_SYNCOBJ_ERR_ARGUMENT,
          "CREATE_SIGNALED rejected on TIMELINE");

    /* Wrong-kind entry points. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &h) == NTASI_KMD_SYNCOBJ_OK,
          "create timeline");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &hb) == NTASI_KMD_SYNCOBJ_OK,
          "create binary");
    check(ntasi_kmd_syncobj_signal(&s, h) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "signal() rejected on TIMELINE handle");
    check(ntasi_kmd_syncobj_reset(&s, h) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "reset() rejected on TIMELINE handle");
    check(ntasi_kmd_syncobj_submit(&s, hb, 1) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "submit() rejected on BINARY handle");
    check(ntasi_kmd_syncobj_timeline_signal(&s, hb, 1) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "timeline_signal() rejected on BINARY handle");
    check(ntasi_kmd_syncobj_query(&s, hb, 0, &v) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "query() rejected on BINARY handle");

    /* A nonzero point on a BINARY handle is a structural argument error, both
     * for wait and transfer. */
    pt.handle = hb;
    pt.point = 1;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &dummy,
                                        NULL, NULL) == NTASI_KMD_SYNCOBJ_ERR_ARGUMENT,
          "wait on BINARY with nonzero point rejected");
    check(ntasi_kmd_syncobj_transfer(&s, hb, 1, h, 0, 0) == NTASI_KMD_SYNCOBJ_ERR_ARGUMENT,
          "transfer dst BINARY with nonzero dst_point rejected");

    /* Table exhaustion: fill remaining object slots and verify NO_SPACE. */
    int created = 0;
    int rc;
    do {
        rc = ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &dummy);
        if (rc == NTASI_KMD_SYNCOBJ_OK)
            created++;
    } while (rc == NTASI_KMD_SYNCOBJ_OK);
    check(rc == NTASI_KMD_SYNCOBJ_ERR_NO_SPACE, "object table exhaustion reported, not silently dropped");
    check(created > 0, "at least some objects were created before exhaustion");
}

/* =========================================================================
 * honeykrisp-h1-execution.md Step 3: replay tests for hk's exact idioms,
 * end-to-end against the model (plan SS6 item 3). Two of the four idioms
 * the plan lists are already exercised above -- test_transfer_deferred_and_
 * chain() (Scenario 5) is the single-wait/single-signal shape of
 * queue_submit_empty()'s chain, and test_queue_timeline_idiom() (Scenario
 * 7) is the pre-signal-to-1 + monotone-increment queue init idiom. The two
 * tests below go further: test_hk_queue_submit_empty_multi_wait_multi_
 * signal() replays queue_submit_empty()'s REAL fan-in/fan-out shape (N
 * waits, M signals, all funneling through ONE queue timeline point -- not
 * the simplified 1-wait/1-signal case), and test_hk_queue_submit_looped_
 * final_slice_barrier() replays queue_submit_looped()'s has_in_syncs=first/
 * has_out_syncs=last rule, neither of which the existing scenarios cover.
 * A third addition, test_hk_debug_wait_registered_before_signal(),
 * tightens test_queue_timeline_idiom()'s AGX_DBG_SYNC replay: that existing
 * test registers its wait AFTER the signal already happened (trivially
 * SATISFIED); this one registers it in the REAL hk_queue_submit() order
 * (materialize, THEN register the debug wait, THEN GPU completion signals
 * it later) -- the actually load-bearing ordering.
 * ========================================================================= */

/* --- Step 3 idiom 1 (extended): queue_submit_empty()'s real fan-in/fan-out
 * shape (hk_queue.c:45-77, VERIFIED). Two external waits (one BINARY, one
 * TIMELINE) are each transferred into their OWN, monotonically-increasing
 * queue-timeline point (hk_queue.c:58-59's `++queue->drm.timeline_value`
 * runs once per wait, inside the wait loop); then BOTH out-fences are
 * transferred FROM THE SAME FINAL point -- `queue->drm.timeline_value` is
 * only re-read, never incremented again, in the signal loop
 * (hk_queue.c:72-73) -- so all out-fences gate on the LAST wait's point,
 * not their own. This test also proves an out-of-order-completion property
 * that falls directly out of kmd_syncobj.c's independent-per-edge
 * propagate(): the FIRST wait (mapped to the lower intermediate point)
 * never signals at all in this test, yet the out-fences still resolve --
 * because the SECOND wait alone drives the queue timeline's signaled_point
 * to the final value the out-fences actually wait on. Real timeline
 * syncobjs behave exactly this way (signaled_point is the max of every
 * points explicitly reached, order-independent), so this is not a
 * relaxation of the model, it's the correct replay of what
 * queue_submit_empty()'s structure actually requires of the KMD. */
static void test_hk_queue_submit_empty_multi_wait_multi_signal(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t q, w0_binary, w1_timeline, dst0, dst1, waiter_dst0;
    uint64_t timeline_value = 1; /* post-init pre-signal-to-1, hk_queue.c:985-990 */
    uint64_t v;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &q) == NTASI_KMD_SYNCOBJ_OK,
          "create queue timeline");
    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "pre-signal queue timeline to 1");

    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &w0_binary) == NTASI_KMD_SYNCOBJ_OK,
          "create wait[0] (binary semaphore)");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &w1_timeline) == NTASI_KMD_SYNCOBJ_OK,
          "create wait[1] (timeline semaphore)");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &dst0) == NTASI_KMD_SYNCOBJ_OK,
          "create signal[0] out-fence");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &dst1) == NTASI_KMD_SYNCOBJ_OK,
          "create signal[1] out-fence");

    /* hk_queue.c:52-60 wait loop: one transfer per wait, each its own
     * ++timeline_value point. wait[0] is a binary semaphore (wait_value
     * always 0 for VK_SEMAPHORE_TYPE_BINARY); wait[1] is a timeline
     * semaphore waiting for point 5. */
    timeline_value++; /* -> 2 */
    check(ntasi_kmd_syncobj_transfer(&s, q, timeline_value, w0_binary, 0, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer wait[0](binary) -> queue timeline @2");
    timeline_value++; /* -> 3 */
    check(ntasi_kmd_syncobj_transfer(&s, q, timeline_value, w1_timeline, 5, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer wait[1](timeline@5) -> queue timeline @3");

    /* hk_queue.c:65-74 signal loop: BOTH out-fences transfer from the SAME
     * final timeline_value (3) -- queue->drm.timeline_value is not
     * incremented again in this loop, only re-read. */
    check(ntasi_kmd_syncobj_transfer(&s, dst0, 100, q, timeline_value, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer queue timeline@3 -> signal[0]@100");
    check(ntasi_kmd_syncobj_transfer(&s, dst1, 200, q, timeline_value, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer queue timeline@3 -> signal[1]@200");

    check(ntasi_kmd_syncobj_query(&s, dst0, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query dst0 before any wait resolves");
    check(v == 0, "dst0 unresolved: neither underlying wait has signaled yet");

    /* A WAIT_FOR_SUBMIT waiter on dst0@100, registered while the chain is
     * still fully unresolved (dst0@100 IS materialized by the transfer
     * above, so this must be PENDING, never ENOENT). */
    pt.handle = dst0;
    pt.point = 100;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
                                        NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter_dst0, &r,
                                        NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin dst0@100, chain fully unresolved");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "dst0@100 wait PENDING before either underlying wait signals");

    /* Signal ONLY wait[1] (the one mapped to the FINAL point, 3). wait[0]
     * (mapped to the intermediate point, 2) is deliberately never signaled
     * in this test. */
    check(ntasi_kmd_syncobj_timeline_signal(&s, w1_timeline, 5) == NTASI_KMD_SYNCOBJ_OK,
          "signal wait[1] to point 5 (wait[0] left permanently unsignaled)");

    check(ntasi_kmd_syncobj_query(&s, q, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query queue timeline after wait[1] alone");
    check(v == 3, "queue timeline jumped straight to 3 -- the edge for point 2 (wait[0]) never had to resolve");

    check(ntasi_kmd_syncobj_query(&s, dst0, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query dst0 after wait[1] alone");
    check(v == 100, "dst0 resolved by wait[1] alone, wait[0] never signaled");
    check(ntasi_kmd_syncobj_query(&s, dst1, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query dst1 after wait[1] alone");
    check(v == 200, "dst1 (fan-out from the SAME queue point) resolved identically to dst0");

    check(ntasi_kmd_syncobj_wait_poll(&s, waiter_dst0, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll dst0@100 waiter after wait[1] alone");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "dst0@100 waiter released by wait[1] alone (fan-in is OR, not AND)");
}

/* --- Step 3 idiom 2: the AGX_DBG_SYNC debug wait's REAL ordering
 * (hk_queue.c:899-904, VERIFIED). Unlike test_queue_timeline_idiom()
 * (Scenario 7), which registers its wait AFTER the signal has already
 * happened, hk_queue_submit() actually registers the debug wait AFTER
 * queue_submit() returns (which is when the out-sync's point is
 * materialized -- a real submission ioctl attaches the out-sync
 * synchronously) but BEFORE the GPU has necessarily completed the work
 * (the async completion IRQ that actually calls timeline_signal()). This
 * is the ordering DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT exists for. */
static void test_hk_debug_wait_registered_before_signal(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t q, waiter;
    uint64_t timeline_value = 1;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &q) == NTASI_KMD_SYNCOBJ_OK,
          "create queue timeline");
    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "pre-signal queue timeline to 1");

    /* queue_submit(): a real (non-empty) submission attaches the queue's
     * progress out-sync synchronously (hk_queue.c:805-809's
     * ++queue->drm.timeline_value) -- modeled as submit(), which
     * materializes without signaling. */
    timeline_value++; /* -> 2 */
    check(ntasi_kmd_syncobj_submit(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "queue_submit() materializes point 2 (ioctl issued, GPU work not yet done)");

    /* hk_queue_submit() then does the AGX_DBG_SYNC wait, registered HERE --
     * after materialize, before signal. WAIT_ALL | WAIT_FOR_SUBMIT on a
     * single handle, exactly hk_queue.c:899-904's flag combination. */
    pt.handle = q;
    pt.point = timeline_value;
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_ALL | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
              NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "AGX_DBG_SYNC wait registered right after queue_submit() returns");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING,
          "materialized-but-not-signaled at registration time -> PENDING, not SATISFIED and not ENOENT");

    /* Nothing else changes the world in between -- a poll without any
     * intervening call must still be PENDING (the model has no spurious
     * wakeups). */
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll before GPU completion");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "still PENDING with no intervening signal");

    /* GPU completion IRQ/DPC finally calls timeline_signal(). */
    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "GPU completion signals point 2");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll after GPU completion");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "debug wait released by the real completion signal");
}

/* --- Step 3 idiom 3: queue_submit_looped()'s final-slice barrier rule
 * (hk_queue.c:292-376, VERIFIED). A command buffer too large for one
 * SUBMIT ioctl is sliced into N physical ioctls to the SAME queue_id;
 * `has_in_syncs = first` (:353) and `has_out_syncs = last` (:354) mean only
 * the FIRST slice's ioctl carries submit->syncs/in_sync_count, and only the
 * LAST slice's ioctl carries the out-sync array (signal_count out-syncs +
 * the queue-progress out-sync, hk_queue.c:862-871) -- every OTHER
 * (middle) slice passes in_sync_count=0 AND out_sync_count=0 (:362-364),
 * i.e. it is completely invisible to syncobj machinery. From this port's
 * syncobj-core model's perspective, an N-slice looped submission therefore
 * collapses to exactly ONE materialize (submit()) + ONE eventual signal
 * (timeline_signal()) pair on the queue timeline, timed as if emitted with
 * the LAST slice -- this test proves both halves of that: middle slices
 * touch nothing, and a waiter registered right after the last slice's
 * ioctl (materialize) but before GPU completion sees the same PENDING ->
 * SATISFIED transition idiom 2 above proves for the non-looped case. */
static void test_hk_queue_submit_looped_final_slice_barrier(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t q, waiter;
    uint64_t timeline_value = 1, before_clock, after_middle_slices_clock;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &q) == NTASI_KMD_SYNCOBJ_OK,
          "create queue timeline");
    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "pre-signal queue timeline to 1");

    check(ntasi_kmd_syncobj_query(&s, q, NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED, &v) == NTASI_KMD_SYNCOBJ_OK,
          "query last-submitted before looped submission");
    check(v == 1, "still just the init pre-signal");
    before_clock = ntasi_kmd_syncobj_clock(&s);

    /* Slices 0 and 1 of a 3-slice loop (commands_remaining > 0, first=true
     * only for slice 0, last=true only for slice 2): neither has_in_syncs
     * nor has_out_syncs for these two, so NO syncobj-core call is made at
     * all for them -- that absence IS the property under test. */
    /* (slice 0: first=true, last=false -- no out-syncs, so still nothing
     *  materializes on the queue timeline)
     * (slice 1: first=false, last=false -- nothing at all) */

    check(ntasi_kmd_syncobj_query(&s, q, NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED, &v) == NTASI_KMD_SYNCOBJ_OK,
          "query last-submitted after middle slices");
    check(v == 1, "middle slices (has_in_syncs=false, has_out_syncs=false) left the queue timeline untouched");
    after_middle_slices_clock = ntasi_kmd_syncobj_clock(&s);
    check(after_middle_slices_clock == before_clock,
          "the logical clock itself didn't move either -- literally zero syncobj-core calls for middle slices");

    /* Slice 2 (last=true): this is the only ioctl in the loop that carries
     * out_sync_count > 0, so it is the only one that materializes the
     * queue's progress out-sync (hk_queue.c:805-809's ++timeline_value,
     * conceptually shared by the whole queue_submit() call regardless of
     * how many physical ioctls it took). */
    timeline_value++; /* -> 2 */
    check(ntasi_kmd_syncobj_submit(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "last slice's ioctl materializes point 2");

    /* hk_queue_submit()'s AGX_DBG_SYNC wait runs once, after the WHOLE
     * (potentially multi-ioctl) queue_submit() returns -- i.e. after slice
     * 2, never in between. */
    pt.handle = q;
    pt.point = timeline_value;
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_ALL | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
              NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "debug wait registered after the whole looped submission returns");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "materialized by the last slice, not yet GPU-completed -> PENDING");

    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "GPU completes the whole looped submission, signals point 2");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK, "poll after completion");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "looped submission's debug wait released exactly once, at the end");
}

/* =========================================================================
 * REGRESSION: SYNCOBJ_CREATE's missing "kind" field (gpu/agxkmd/README.md
 * "Known gap", now resolved -- see kmd_syncobj.h's "OBJECT MODEL --
 * REVISED"). Before this fix, kmd-syncobj-core required every object's kind
 * to be fixed AT create() time, which does not compose with the real,
 * kind-less drm_syncobj_create ioctl: agxkmd's ioctl_sync.c had no choice
 * but to create every SYNCOBJ_CREATE object as BINARY (the only "faithful"
 * reading available under the old model), so hk_queue_init()'s very next
 * call -- drmSyncobjTimelineSignal() on that SAME just-created handle,
 * hk_queue.c:976,985-990 -- returned NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND. That
 * is queue creation, i.e. vkCreateDevice itself: this was a fatal,
 * unconditional failure of the very first honeykrisp Vulkan device to ever
 * try to open on Windows, not an edge case. test_hk_queue_create_kindless_
 * then_timeline_use() below replays hk_queue.c's EXACT sequence and handle
 * -- create(flags=0) -> timeline_signal -> transfer -> timeline_wait, same
 * order the real functions run in -- end to end, so this specific failure
 * can never come back silently: if create()'s kind ever regresses to being
 * fixed eagerly again, this test's timeline_signal() call fails with
 * ERR_WRONG_KIND exactly as the real bug did.
 * ========================================================================= */

/* --- Regression: hk's exact per-queue-timeline sequence, kind-less create.
 * Unlike test_queue_timeline_idiom() (Scenario 7) and test_hk_debug_wait_
 * registered_before_signal(), which both create the queue handle with an
 * explicit NTASI_KMD_SYNCOBJ_TIMELINE kind (the pre-fix-shaped API), THIS
 * test creates it NTASI_KMD_SYNCOBJ_UNTYPED -- the literal mirror of
 * `drmSyncobjCreate(dev->dev.fd, 0, &queue->drm.syncobj)` (hk_queue.c:976,
 * flags=0, no kind parameter exists to pass) -- and lets the very next call
 * establish its kind, exactly as agxkmd's ioctl_sync.c now does for real. */
static void test_hk_queue_create_kindless_then_timeline_use(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t q, wait_handle, waiter;
    uint64_t timeline_value = 1, v;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;

    ntasi_kmd_syncobj_store_init(&s);

    /* 1. CREATE: hk_queue.c:976, drmSyncobjCreate(fd, 0, &queue->drm.syncobj)
     * -- kind-less, flags=0. Pre-fix, this module required an explicit
     * BINARY/TIMELINE kind here; UNTYPED is the faithful mirror of the real
     * ioctl, which has no kind field at all (struct drm_syncobj_create,
     * drm.h:894-898: only `handle` out and `flags` in). */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &q) == NTASI_KMD_SYNCOBJ_OK,
          "drmSyncobjCreate(flags=0) equivalent: create UNTYPED");

    /* 2. TIMELINE_SIGNAL: hk_queue.c:985-990, drmSyncobjTimelineSignal(fd,
     * &queue->drm.syncobj, &initial_value=1, 1), TEN LINES LATER, on the
     * SAME handle, with NO intervening use. THIS is the exact call that
     * used to fail ERR_WRONG_KIND (the object was forced BINARY by
     * ioctl_sync.c's old create() call) -- it must now succeed and commit
     * `q` to TIMELINE. */
    check(ntasi_kmd_syncobj_timeline_signal(&s, q, timeline_value) == NTASI_KMD_SYNCOBJ_OK,
          "drmSyncobjTimelineSignal on the just-created kind-less handle: "
          "THE regression this test exists for");
    check(ntasi_kmd_syncobj_query(&s, q, 0, &v) == NTASI_KMD_SYNCOBJ_OK,
          "q is now a real TIMELINE handle (query no longer ERR_WRONG_KIND)");
    check(v == 1, "queue timeline pre-signaled to 1, same as test_queue_timeline_idiom()");

    /* 3. TRANSFER: hk_queue.c:58 (queue_submit_empty()'s wait loop),
     * drmSyncobjTransfer(fd, queue->drm.syncobj, ++queue->drm.timeline_value,
     * syncobj, wait->wait_value, 0) -- an external wait fence transferred
     * into the queue timeline at the next point. `wait_handle` here stands
     * in for `syncobj` (an already-signaled binary wait semaphore, so the
     * transfer resolves `q`@2 immediately, matching test_transfer_direct()'s
     * "already satisfied at transfer time" shape). */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY,
                                    NTASI_KMD_SYNCOBJ_CREATE_SIGNALED,
                                    &wait_handle) == NTASI_KMD_SYNCOBJ_OK,
          "create external wait fence (already signaled)");
    timeline_value++; /* -> 2, hk_queue.c:59's ++queue->drm.timeline_value */
    check(ntasi_kmd_syncobj_transfer(&s, q, timeline_value, wait_handle, 0, 0) ==
              NTASI_KMD_SYNCOBJ_OK,
          "drmSyncobjTransfer equivalent: wait fence -> queue timeline @2");
    check(ntasi_kmd_syncobj_query(&s, q, 0, &v) == NTASI_KMD_SYNCOBJ_OK, "query q after transfer");
    check(v == 2, "queue timeline resolved to 2 immediately (src was already signaled)");

    /* 4. TIMELINE_WAIT: hk_queue.c:899-904, the AGX_DBG_SYNC debug wait --
     * drmSyncobjTimelineWait(fd, &queue->drm.syncobj, &queue->drm.timeline_
     * value, 1, INT64_MAX, WAIT_FOR_SUBMIT, NULL). `q` is already at 2, so
     * this must be immediately SATISFIED. */
    pt.handle = q;
    pt.point = timeline_value;
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &pt, 1, NTASI_KMD_SYNCOBJ_WAIT_ALL | NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT,
              NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "drmSyncobjTimelineWait equivalent: AGX_DBG_SYNC-style wait on q@2");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED,
          "hk's full kind-less create -> timeline_signal -> transfer -> timeline_wait "
          "sequence completes end-to-end");
}

/* --- Regression companion: the fix removes a FALSE constraint, not every
 * constraint -- a genuinely contradictory sequence (mixing binary- and
 * timeline-shaped ops on the SAME handle) must still fail ERR_WRONG_KIND,
 * whether the handle started out UNTYPED or was given an explicit kind at
 * create(). */
static void test_kindless_create_contradictory_sequence_still_rejected(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h_becomes_timeline, h_becomes_binary, h_signaled_at_create;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);

    /* UNTYPED, first use is timeline_signal -> permanently TIMELINE; a
     * later binary-shaped op on the SAME handle must still be rejected. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &h_becomes_timeline) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED (will become TIMELINE)");
    check(ntasi_kmd_syncobj_timeline_signal(&s, h_becomes_timeline, 1) == NTASI_KMD_SYNCOBJ_OK,
          "timeline_signal commits UNTYPED -> TIMELINE");
    check(ntasi_kmd_syncobj_signal(&s, h_becomes_timeline) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "signal() on a now-TIMELINE handle still rejected -- not a blanket relaxation");
    check(ntasi_kmd_syncobj_reset(&s, h_becomes_timeline) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "reset() on a now-TIMELINE handle still rejected");

    /* UNTYPED, first use is signal() -> permanently BINARY; a later
     * timeline-shaped op on the SAME handle must still be rejected. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &h_becomes_binary) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED (will become BINARY)");
    check(ntasi_kmd_syncobj_signal(&s, h_becomes_binary) == NTASI_KMD_SYNCOBJ_OK,
          "signal() commits UNTYPED -> BINARY");
    check(ntasi_kmd_syncobj_submit(&s, h_becomes_binary, 1) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "submit() on a now-BINARY handle still rejected");
    check(ntasi_kmd_syncobj_timeline_signal(&s, h_becomes_binary, 1) ==
              NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "timeline_signal() on a now-BINARY handle still rejected");
    check(ntasi_kmd_syncobj_query(&s, h_becomes_binary, 0, &v) == NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "query() on a now-BINARY handle still rejected");

    /* UNTYPED + CREATE_SIGNALED: the flag itself is the kind-implying
     * operation (VERIFIED vk_drm_syncobj_init only ever sets it for a
     * binary-intended object) -- commits to BINARY, already signaled, right
     * at create(), before any other call. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED,
                                    NTASI_KMD_SYNCOBJ_CREATE_SIGNALED,
                                    &h_signaled_at_create) == NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED + CREATE_SIGNALED");
    check(ntasi_kmd_syncobj_timeline_signal(&s, h_signaled_at_create, 1) ==
              NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "CREATE_SIGNALED already committed this handle to BINARY -- timeline_signal rejected");
    {
        uint32_t waiter;
        enum ntasi_kmd_syncobj_wait_result r;
        struct ntasi_kmd_syncobj_point pt = {.handle = h_signaled_at_create, .point = 0};
        check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
                                            &waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
              "wait on the CREATE_SIGNALED handle");
        check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED,
              "CREATE_SIGNALED delivered an already-signaled BINARY handle");
    }
}

/* --- Regression companion: a ZERO point against an UNTYPED handle is
 * genuinely ambiguous (structurally valid for either eventual kind) and
 * must NOT commit one -- the handle stays free to become either kind
 * afterward. Exercises both transfer() and wait_begin() at point 0, and
 * both eventual directions (TIMELINE, BINARY), proving the conservative
 * "treat like unsignaled BINARY until something else commits it" choice
 * (kmd_syncobj.c's ensure_kind()/propagate()/evaluate() notes) doesn't
 * accidentally become a permanent commitment either. */
static void test_kindless_create_zero_point_does_not_commit_kind(void)
{
    struct ntasi_kmd_syncobj_store s;
    uint32_t h_wait_then_timeline, h_wait_then_binary, dst, src, waiter;
    enum ntasi_kmd_syncobj_wait_result r;
    struct ntasi_kmd_syncobj_point pt;
    uint64_t v;

    ntasi_kmd_syncobj_store_init(&s);

    /* wait_begin() at point 0 on a fresh UNTYPED handle must not block the
     * handle from later becoming TIMELINE via submit(). */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &h_wait_then_timeline) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED #1");
    pt.handle = h_wait_then_timeline;
    pt.point = 0;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin point 0 on UNTYPED handle");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING,
          "point 0 on UNTYPED treated like unsignaled BINARY -- PENDING, not trivially SATISFIED");
    check(ntasi_kmd_syncobj_submit(&s, h_wait_then_timeline, 5) == NTASI_KMD_SYNCOBJ_OK,
          "submit() still succeeds after a point-0 wait -- kind was never locked to BINARY");

    /* wait_begin() at point 0 on a fresh UNTYPED handle must not block the
     * handle from later becoming BINARY via signal(). */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &h_wait_then_binary) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED #2");
    pt.handle = h_wait_then_binary;
    pt.point = 0;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait_begin point 0 on UNTYPED handle #2");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_PENDING, "same PENDING result, other eventual kind");
    check(ntasi_kmd_syncobj_signal(&s, h_wait_then_binary) == NTASI_KMD_SYNCOBJ_OK,
          "signal() still succeeds after a point-0 wait -- kind was never locked to TIMELINE");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "poll after the signal that committed it to BINARY");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED, "the point-0 wait releases once actually signaled");

    /* transfer() at dst_point=0/src_point=0 between two UNTYPED handles:
     * resolves via the conservative binary-like default (propagate()'s
     * `!= TIMELINE` branch), without committing either handle's kind. */
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &dst) == NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED dst");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED,
                                    NTASI_KMD_SYNCOBJ_CREATE_SIGNALED, &src) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create UNTYPED+CREATE_SIGNALED src (already committed BINARY, already signaled)");
    check(ntasi_kmd_syncobj_transfer(&s, dst, 0, src, 0, 0) == NTASI_KMD_SYNCOBJ_OK,
          "transfer @0/@0 between an UNTYPED dst and an already-signaled BINARY src");

    pt.handle = dst;
    pt.point = 0;
    check(ntasi_kmd_syncobj_wait_begin(&s, &pt, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE, &waiter,
                                        &r, NULL) == NTASI_KMD_SYNCOBJ_OK,
          "wait dst after the zero-point transfer");
    check(r == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED,
          "dst resolved by propagate()'s binary-like default even while still UNTYPED");
    check(ntasi_kmd_syncobj_submit(&s, dst, 9) == NTASI_KMD_SYNCOBJ_OK,
          "dst's kind was never locked -- submit() still commits it to TIMELINE afterward");
    check(ntasi_kmd_syncobj_query(&s, dst, NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED, &v) ==
              NTASI_KMD_SYNCOBJ_OK,
          "dst is now queryable as a real TIMELINE handle");
    check(v == 9, "materialized point recorded correctly post-commit");
}

/* SUBMIT carries an array of out-syncs.  A bad element at the end of that
 * array must not partially materialize earlier points or commit an UNTYPED
 * handle's kind: the ioctl has not published work, so no promise exists. */
static void test_submit_many_is_atomic(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_point points[3];
    uint32_t timeline, binary, untyped;
    uint64_t value;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &timeline) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create batch timeline");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_BINARY, 0, &binary) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create batch binary");
    check(ntasi_kmd_syncobj_create(&s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &untyped) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create batch untyped");

    points[0] = (struct ntasi_kmd_syncobj_point){.handle = timeline, .point = 41};
    points[1] = (struct ntasi_kmd_syncobj_point){.handle = untyped, .point = 17};
    points[2] = (struct ntasi_kmd_syncobj_point){.handle = binary, .point = 0};
    check(ntasi_kmd_syncobj_submit_many(&s, points, 3) ==
              NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND,
          "batch rejects later binary handle");
    check(ntasi_kmd_syncobj_query(&s, timeline,
                                   NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED, &value) ==
              NTASI_KMD_SYNCOBJ_OK && value == 0,
          "failed batch did not materialize earlier timeline point");
    check(ntasi_kmd_syncobj_signal(&s, untyped) == NTASI_KMD_SYNCOBJ_OK,
          "failed batch did not commit earlier untyped handle to timeline");

    points[0] = (struct ntasi_kmd_syncobj_point){.handle = timeline, .point = 4};
    points[1] = (struct ntasi_kmd_syncobj_point){.handle = timeline, .point = 12};
    points[2] = (struct ntasi_kmd_syncobj_point){.handle = timeline, .point = 8};
    check(ntasi_kmd_syncobj_submit_many(&s, points, 3) == NTASI_KMD_SYNCOBJ_OK,
          "batch accepts duplicate timeline handles");
    check(ntasi_kmd_syncobj_query(&s, timeline,
                                   NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED, &value) ==
              NTASI_KMD_SYNCOBJ_OK && value == 12,
          "duplicate batch clamps to maximum materialized point");

    check(ntasi_kmd_syncobj_submit_many(&s, NULL, 1) ==
              NTASI_KMD_SYNCOBJ_ERR_ARGUMENT,
          "batch rejects null point array");
    check(ntasi_kmd_syncobj_submit_many(&s, points, 0) ==
              NTASI_KMD_SYNCOBJ_ERR_ARGUMENT,
          "batch rejects empty point set");
}

static void test_reversible_mixed_output_transaction(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_output outputs[3];
    struct ntasi_kmd_syncobj_output_transaction tx;
    uint32_t binary = 0;
    uint32_t timeline = 0;
    uint64_t before_clock;
    uint64_t value;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_BINARY,
              NTASI_KMD_SYNCOBJ_CREATE_SIGNALED, &binary) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_create(
                  &s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &timeline) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "create reversible mixed-output fixture");
    outputs[0] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = binary, .point = 0};
    outputs[1] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_TIMELINE, .handle = timeline, .point = 7};
    outputs[2] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_TIMELINE, .handle = timeline, .point = 11};
    before_clock = s.clock;
    memset(&tx, 0, sizeof(tx));
    check(ntasi_kmd_syncobj_output_prepare(&s, outputs, 3, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.clock == before_clock && s.objects[binary - 1u].binary_signaled &&
              s.objects[timeline - 1u].kind == NTASI_KMD_SYNCOBJ_UNTYPED &&
              tx.record_count == 2,
          "prepare snapshots unique outputs without mutation");
    check(ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              !s.objects[binary - 1u].binary_signaled &&
              ntasi_kmd_syncobj_query(
                  &s, timeline, NTASI_KMD_SYNCOBJ_QUERY_LAST_SUBMITTED,
                  &value) == NTASI_KMD_SYNCOBJ_OK &&
              value == 11,
          "apply resets binary and materializes maximum timeline point");
    check(ntasi_kmd_syncobj_output_rollback(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.clock == before_clock && s.objects[binary - 1u].binary_signaled &&
              s.objects[timeline - 1u].kind == NTASI_KMD_SYNCOBJ_UNTYPED,
          "rollback restores exact object kinds, payloads, and clock");
    check(ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              tx.state == 0 && tx.record_count == 0 &&
              s.objects[binary - 1u].submission_refs == 1 &&
              s.objects[timeline - 1u].submission_refs == 1 &&
              ntasi_kmd_syncobj_destroy(&s, timeline) ==
                  NTASI_KMD_SYNCOBJ_ERR_BUSY,
          "rolled-back transaction can reapply and commit");
    check(ntasi_kmd_syncobj_output_signal_many(&s, outputs, 3) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.objects[binary - 1u].binary_signaled &&
              s.objects[timeline - 1u].signaled_point == 11 &&
              s.objects[binary - 1u].submission_refs == 0 &&
              s.objects[timeline - 1u].submission_refs == 0,
          "mixed completion atomically terminates every output wait");
}

static void test_output_transaction_failures_are_atomic(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_output outputs[2];
    struct ntasi_kmd_syncobj_output_transaction tx;
    struct ntasi_kmd_syncobj_output_transaction before;
    struct ntasi_kmd_syncobj_store before_store;
    uint32_t handle;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &handle) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create atomic output failure fixture");
    outputs[0] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = handle, .point = 0};
    outputs[1] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_TIMELINE, .handle = handle, .point = 4};
    memset(&tx, 0x5a, sizeof(tx));
    before = tx;
    before_store = s;
    check(ntasi_kmd_syncobj_output_prepare(&s, outputs, 2, &tx) ==
                  NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND &&
              memcmp(&tx, &before, sizeof(tx)) == 0 &&
              s.objects[handle - 1u].kind == NTASI_KMD_SYNCOBJ_UNTYPED,
          "mixed duplicate kind fails without changing output or store");
    check(ntasi_kmd_syncobj_output_signal_many(&s, outputs, 2) ==
                  NTASI_KMD_SYNCOBJ_ERR_WRONG_KIND &&
              memcmp(&s, &before_store, sizeof(s)) == 0,
          "invalid mixed completion leaves the whole store unchanged");

    outputs[1] = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = handle, .point = 0};
    check(ntasi_kmd_syncobj_output_prepare(&s, outputs, 2, &tx) ==
              NTASI_KMD_SYNCOBJ_OK,
          "prepare stale-clock fixture");
    s.clock++;
    check(ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_ERR_ARGUMENT &&
              s.objects[handle - 1u].kind == NTASI_KMD_SYNCOBJ_UNTYPED &&
              ntasi_kmd_syncobj_output_abort(&tx) == NTASI_KMD_SYNCOBJ_OK,
          "intervening mutation rejects apply and remains abortable");
}

static void test_overlapping_output_references(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_syncobj_output_transaction first;
    struct ntasi_kmd_syncobj_output_transaction second;
    uint32_t handle = 0;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_BINARY, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "create overlapping output fixture");
    output = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = handle, .point = 0};
    check(ntasi_kmd_syncobj_output_prepare(&s, &output, 1, &first) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &first) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&first) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_prepare(&s, &output, 1, &second) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &second) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&second) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.objects[handle - 1u].submission_refs == 2,
          "overlapping submissions retain one reference each");
    check(ntasi_kmd_syncobj_output_signal_many(&s, &output, 1) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.objects[handle - 1u].submission_refs == 1 &&
              ntasi_kmd_syncobj_destroy(&s, handle) ==
                  NTASI_KMD_SYNCOBJ_ERR_BUSY &&
              ntasi_kmd_syncobj_output_signal_many(&s, &output, 1) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.objects[handle - 1u].submission_refs == 0 &&
              ntasi_kmd_syncobj_destroy(&s, handle) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "each terminal outcome releases exactly one reference");
}

static void test_read_only_async_dependency_query(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_store before;
    uint32_t binary = 0, timeline = 0;
    bool signaled = true;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_UNTYPED, 0, &binary) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_create(
                  &s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &timeline) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "create async dependency query fixtures");
    before = s;
    check(ntasi_kmd_syncobj_is_signaled(
              &s, NTASI_KMD_SYNCOBJ_BINARY, binary, 0, &signaled) ==
                  NTASI_KMD_SYNCOBJ_OK && !signaled &&
              memcmp(&s, &before, sizeof(s)) == 0,
          "binary query does not commit an untyped object");
    check(ntasi_kmd_syncobj_is_signaled(
              &s, NTASI_KMD_SYNCOBJ_TIMELINE, timeline, 0, &signaled) ==
                  NTASI_KMD_SYNCOBJ_OK && signaled &&
              ntasi_kmd_syncobj_is_signaled(
                  &s, NTASI_KMD_SYNCOBJ_TIMELINE, timeline, 4, &signaled) ==
                  NTASI_KMD_SYNCOBJ_OK && !signaled &&
              ntasi_kmd_syncobj_timeline_signal(&s, timeline, 4) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_is_signaled(
                  &s, NTASI_KMD_SYNCOBJ_TIMELINE, timeline, 3, &signaled) ==
                  NTASI_KMD_SYNCOBJ_OK && signaled,
          "timeline query honors point zero and monotonic completion");
}

static void test_failed_gpu_outcome_is_not_wait_success(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_syncobj_output_transaction tx;
    struct ntasi_kmd_syncobj_point point;
    enum ntasi_kmd_syncobj_wait_result result;
    uint32_t binary = 0, timeline = 0, transferred = 0, waiter = 0;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_BINARY, 0, &binary) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create failed-outcome binary");
    output = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = binary, .point = 0};
    check(ntasi_kmd_syncobj_output_prepare(&s, &output, 1, &tx) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&tx) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "arm failed-outcome binary");
    point = (struct ntasi_kmd_syncobj_point){.handle = binary, .point = 0};
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
              &waiter, &result, NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_PENDING,
          "failed-outcome waiter starts pending");
    check(ntasi_kmd_syncobj_output_complete_many(
              &s, &output, 1, false) == NTASI_KMD_SYNCOBJ_OK,
          "failed GPU outcome releases binary");
    check(ntasi_kmd_syncobj_wait_poll(&s, waiter, &result, NULL) ==
              NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_FAILED,
          "pending waiter observes failed GPU outcome");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
              &waiter, &result, NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_FAILED,
          "late waiter retains failed GPU outcome");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);
    check(ntasi_kmd_syncobj_reset(&s, binary) == NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_wait_begin(
                  &s, &point, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
                  &waiter, &result, NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_PENDING,
          "binary reset replaces failed payload");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);

    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &timeline) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_create(
                  &s, NTASI_KMD_SYNCOBJ_BINARY, 0, &transferred) ==
                  NTASI_KMD_SYNCOBJ_OK,
          "create failed timeline and transfer destination");
    output = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_TIMELINE,
        .handle = timeline,
        .point = 7};
    check(ntasi_kmd_syncobj_output_prepare(&s, &output, 1, &tx) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_complete_many(
                  &s, &output, 1, false) == NTASI_KMD_SYNCOBJ_OK,
          "failed GPU outcome releases timeline point");
    point = (struct ntasi_kmd_syncobj_point){.handle = timeline, .point = 7};
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
              &waiter, &result, NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_FAILED,
          "timeline failure is retained at its point");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);
    point.point = 6;
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
              &waiter, &result, NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_SATISFIED,
          "earlier timeline point remains successful");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);
    check(ntasi_kmd_syncobj_transfer(
              &s, transferred, 0, timeline, 7, 0) ==
              NTASI_KMD_SYNCOBJ_OK,
          "transfer failed timeline point to binary");
    point = (struct ntasi_kmd_syncobj_point){.handle = transferred, .point = 0};
    check(ntasi_kmd_syncobj_wait_begin(
              &s, &point, 1, 0, NTASI_KMD_SYNCOBJ_TIMEOUT_INFINITE,
              &waiter, &result, NULL) == NTASI_KMD_SYNCOBJ_OK &&
              result == NTASI_KMD_SYNCOBJ_WAIT_FAILED,
          "transfer propagates failed outcome");
    ntasi_kmd_syncobj_wait_cancel(&s, waiter);
}

static void test_binary_reset_detaches_inflight_output(void)
{
    struct ntasi_kmd_syncobj_store s;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_syncobj_output_transaction tx;
    uint32_t binary = 0;

    ntasi_kmd_syncobj_store_init(&s);
    check(ntasi_kmd_syncobj_create(
              &s, NTASI_KMD_SYNCOBJ_BINARY, 0, &binary) ==
              NTASI_KMD_SYNCOBJ_OK,
          "create binary payload-replacement fixture");
    output = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = binary, .point = 0};
    check(ntasi_kmd_syncobj_output_prepare(&s, &output, 1, &tx) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              s.objects[binary - 1u].submission_refs == 1 &&
              s.objects[binary - 1u].binary_output_attached,
          "producer owns current binary payload");

    check(ntasi_kmd_syncobj_reset(&s, binary) == NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_reset(&s, binary) == NTASI_KMD_SYNCOBJ_OK &&
              s.objects[binary - 1u].submission_refs == 1 &&
              !s.objects[binary - 1u].binary_output_attached &&
              !s.objects[binary - 1u].binary_signaled &&
              !s.objects[binary - 1u].binary_failed,
          "reset twice replaces handle payload without dropping producer");
    check(ntasi_kmd_syncobj_output_complete_many(
              &s, &output, 1, false) == NTASI_KMD_SYNCOBJ_OK &&
              s.objects[binary - 1u].submission_refs == 0 &&
              !s.objects[binary - 1u].binary_output_attached &&
              !s.objects[binary - 1u].binary_signaled &&
              !s.objects[binary - 1u].binary_failed,
          "old failed producer cannot fail or signal replacement payload");

    check(ntasi_kmd_syncobj_output_prepare(&s, &output, 1, &tx) ==
              NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_apply(&s, &tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_commit(&tx) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_output_complete_many(
                  &s, &output, 1, true) == NTASI_KMD_SYNCOBJ_OK &&
              s.objects[binary - 1u].submission_refs == 0 &&
              !s.objects[binary - 1u].binary_output_attached &&
              s.objects[binary - 1u].binary_signaled &&
              !s.objects[binary - 1u].binary_failed,
          "replacement payload can be reused by a later producer");
}

int main(void)
{
    test_binary_signal_wait_reset();
    test_timeline_monotonic_wait();
    test_wait_all_vs_any();
    test_wait_before_signal();
    test_wait_available_materialization();
    test_transfer_direct();
    test_transfer_deferred_and_chain();
    test_query();
    test_queue_timeline_idiom();
    test_timeout();
    test_structural_errors();
    test_hk_queue_submit_empty_multi_wait_multi_signal();
    test_hk_debug_wait_registered_before_signal();
    test_hk_queue_submit_looped_final_slice_barrier();
    test_hk_queue_create_kindless_then_timeline_use();
    test_kindless_create_contradictory_sequence_still_rejected();
    test_kindless_create_zero_point_does_not_commit_kind();
    test_submit_many_is_atomic();
    test_reversible_mixed_output_transaction();
    test_output_transaction_failures_are_atomic();
    test_overlapping_output_references();
    test_read_only_async_dependency_query();
    test_failed_gpu_outcome_is_not_wait_success();
    test_binary_reset_detaches_inflight_output();
    printf("kmd-syncobj: timeline+binary+transfer+wait-before-signal semantics "
           "+ honeykrisp-h1-execution.md Step 3 hk_queue.c idiom replays "
           "+ kind-less SYNCOBJ_CREATE regression passed\n");
    return 0;
}
