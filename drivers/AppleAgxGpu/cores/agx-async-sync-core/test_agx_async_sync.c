/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_async_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static struct ntasi_agx_async_submit submit_args(
    uint32_t queue_id, uint32_t generation, uintptr_t context,
    const uint64_t *inputs, uint32_t input_count,
    const uint64_t *outputs, uint32_t output_count)
{
    struct ntasi_agx_async_submit submit;

    memset(&submit, 0, sizeof(submit));
    submit.queue_id = queue_id;
    submit.queue_generation = generation;
    submit.owner_cookie = (uint64_t)context + UINT64_C(1000);
    submit.context_cookie = context;
    submit.input_fence_tokens = inputs;
    submit.input_count = input_count;
    submit.output_keys = outputs;
    submit.output_count = output_count;
    return submit;
}

static void test_visibility_persistence_and_passive_worker(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t output_keys[] = {50, 51};
    uint64_t submission_token, completion_token, queried;
    uint32_t generation;
    bool enqueue, signaled;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
              NTASI_AGX_ASYNC_OK,
          "open visibility queue");
    submit = submit_args(1, generation, (uintptr_t)0x12345678u,
                         NULL, 0, output_keys, 2);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &submission_token,
              &completion_token, &enqueue) == NTASI_AGX_ASYNC_OK && enqueue,
          "accept copied persistent context and requested passive worker");
    memset(&submit, 0xa5, sizeof(submit));
    output_keys[0] = 999;
    check(ntasi_agx_async_output_query(
              &fences, 50, &queried, &signaled) == NTASI_AGX_ASYNC_OK &&
              queried == completion_token && !signaled &&
              ntasi_agx_async_output_query(
                  &fences, 51, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_OK && queried == completion_token,
          "all outputs are visible before accepted submit returns success");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, generation, &ready) == NTASI_AGX_ASYNC_OK &&
              ready.submission_token == submission_token &&
              ready.context_cookie == (uintptr_t)0x12345678u,
          "passive worker receives copied persistent context");
    check(ntasi_agx_async_worker_publish(&scheduler, submission_token) ==
              NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_cancel(
                  &scheduler, &fences, submission_token, &terminal) ==
                  NTASI_AGX_ASYNC_ERR_BUSY,
          "published work cannot be rolled back by cancel");
    check(ntasi_agx_async_finish(
              &scheduler, &fences, submission_token, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              terminal.context_cookie == (uintptr_t)0x12345678u &&
              !terminal.enqueue_passive_worker &&
              ntasi_agx_async_output_query(
                  &fences, 50, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_OK && signaled,
          "finish returns context and signals visible outputs");
    check(ntasi_agx_async_queue_close(&scheduler, 1, generation) ==
              NTASI_AGX_ASYNC_OK,
          "close drained visibility queue");
}

static void test_strict_fifo_and_cross_queue_wake(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t blocked, input[1], output_a[] = {100}, output_b[] = {101};
    uint64_t token_a, token_b, token_c, completion;
    uint32_t generation_a = 0, generation_b = 0;
    bool enqueue;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_fence_create(&fences, false, &blocked) ==
              NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation_a) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(&scheduler, 2, &generation_b) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare FIFO queues");
    input[0] = blocked;
    submit = submit_args(1, generation_a, 1, input, 1, output_a, 1);
    check(ntasi_agx_async_accept(&scheduler, &fences, &submit, &token_a,
                                 &completion, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && !enqueue,
          "blocked queue head accepted without worker wake");
    submit = submit_args(1, generation_a, 2, NULL, 0, output_b, 1);
    check(ntasi_agx_async_accept(&scheduler, &fences, &submit, &token_b,
                                 &completion, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && !enqueue &&
              ntasi_agx_async_worker_take(
                  &scheduler, 1, generation_a, &ready) ==
                  NTASI_AGX_ASYNC_ERR_STATE,
          "ready follower cannot bypass blocked FIFO head");
    submit = submit_args(2, generation_b, 3, NULL, 0, NULL, 0);
    check(ntasi_agx_async_accept(&scheduler, &fences, &submit, &token_c,
                                 &completion, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_worker_take(
                  &scheduler, 2, generation_b, &ready) ==
                  NTASI_AGX_ASYNC_OK && ready.submission_token == token_c &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, token_c, &terminal) ==
                  NTASI_AGX_ASYNC_OK,
          "independent queue dispatches while first queue waits");
    check(ntasi_agx_async_signal(&scheduler, &fences, blocked, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_signal(&scheduler, &fences, blocked, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && !enqueue,
          "dependency wake is sticky and coalesced");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, generation_a, &ready) == NTASI_AGX_ASYNC_OK &&
              ready.submission_token == token_a &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, token_a, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              terminal.enqueue_passive_worker,
          "head completion exposes already-ready follower");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, generation_a, &ready) == NTASI_AGX_ASYNC_OK &&
              ready.submission_token == token_b &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, token_b, &terminal) ==
                  NTASI_AGX_ASYNC_OK,
          "follower dispatches only after head terminal");
    check(ntasi_agx_async_fence_release(&fences, blocked) ==
              NTASI_AGX_ASYNC_OK,
          "release external dependency reference");
}

static void test_immutable_snapshot_across_output_replacement(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t output_key[] = {200};
    uint64_t first_submit, second_submit, first_completion, second_completion;
    uint64_t snapshot = 0, queried;
    uint32_t generation;
    bool enqueue, signaled;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
              NTASI_AGX_ASYNC_OK,
          "open replacement queue");
    submit = submit_args(1, generation, 10, NULL, 0, output_key, 1);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &first_submit,
              &first_completion, &enqueue) == NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_output_snapshot(
                  &fences, 200, &snapshot) == NTASI_AGX_ASYNC_OK &&
              snapshot == first_completion,
          "capture exact first output payload");
    submit = submit_args(1, generation, 11, NULL, 0, output_key, 1);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &second_submit,
              &second_completion, &enqueue) == NTASI_AGX_ASYNC_OK && !enqueue &&
              first_completion != second_completion &&
              ntasi_agx_async_output_query(
                  &fences, 200, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_OK && queried == second_completion &&
              !signaled,
          "replacement publishes new immutable token without waking follower");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, generation, &ready) == NTASI_AGX_ASYNC_OK &&
              ready.submission_token == first_submit &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, first_submit, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_is_signaled(
                  &fences, snapshot, &signaled) == NTASI_AGX_ASYNC_OK &&
              signaled,
          "old captured payload remains alive and signals after replacement");
    check(ntasi_agx_async_fence_release(&fences, snapshot) ==
              NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_worker_take(
                  &scheduler, 1, generation, &ready) ==
                  NTASI_AGX_ASYNC_OK && ready.submission_token == second_submit &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, second_submit, &terminal) ==
                  NTASI_AGX_ASYNC_OK,
          "snapshot reference and replacement submission retire independently");
    check(ntasi_agx_async_output_unbind(&fences, 200) ==
              NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_output_query(
                  &fences, 200, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_ERR_NOT_FOUND,
          "sync object destruction releases only its current binding");
}

static void test_output_dependency_wakes_other_queue(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t output = 250;
    uint64_t producer, consumers[2], completion, dependency = 0;
    uint32_t producer_generation = 0, consumer_generations[2] = {0, 0};
    uint32_t i;
    bool enqueue;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_queue_open(
              &scheduler, 1, &producer_generation) == NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 2, &consumer_generations[0]) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 3, &consumer_generations[1]) ==
                  NTASI_AGX_ASYNC_OK,
          "open producer and consumer queues");
    submit = submit_args(1, producer_generation, 40, NULL, 0, &output, 1);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &producer,
              &completion, &enqueue) == NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_output_snapshot(
                  &fences, output, &dependency) == NTASI_AGX_ASYNC_OK,
          "producer publishes immutable dependency before execution");
    for (i = 0; i < 2; i++) {
        submit = submit_args(i + 2u, consumer_generations[i],
                             (uintptr_t)i + 41u,
                             &dependency, 1, NULL, 0);
        check(ntasi_agx_async_accept(
                  &scheduler, &fences, &submit, &consumers[i],
                  &completion, &enqueue) == NTASI_AGX_ASYNC_OK && !enqueue,
              "consumer captures producer dependency");
    }
    check(ntasi_agx_async_fence_release(&fences, dependency) ==
              NTASI_AGX_ASYNC_OK,
          "consumers own captured dependency after caller release");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, producer_generation, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == producer &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, producer, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              terminal.enqueue_passive_worker,
          "producer terminal signal reports cross-queue passive wake");
    for (i = 0; i < 2; i++) {
        check(ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
                  ready.submission_token == consumers[i] &&
                  ntasi_agx_async_finish(
                      &scheduler, &fences, consumers[i], &terminal) ==
                      NTASI_AGX_ASYNC_OK,
              "one passive drain handles every newly-ready queue");
    }
    check(ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
              NTASI_AGX_ASYNC_ERR_NOT_FOUND,
          "passive drain reports when no scheduled queue remains");
    check(ntasi_agx_async_output_unbind(&fences, output) ==
              NTASI_AGX_ASYNC_OK,
          "producer output binding can be destroyed after retirement");
}

static void test_cancel_middle_and_defer(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t tokens[3], completion, outputs[3] = {300, 301, 302};
    uint64_t queried;
    uint32_t generation, i;
    bool enqueue, signaled;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
              NTASI_AGX_ASYNC_OK,
          "open cancel queue");
    for (i = 0; i < 3; i++) {
        submit = submit_args(1, generation, (uintptr_t)i + 20u,
                             NULL, 0, &outputs[i], 1);
        check(ntasi_agx_async_accept(
                  &scheduler, &fences, &submit, &tokens[i],
                  &completion, &enqueue) == NTASI_AGX_ASYNC_OK,
              "accept cancel sequence");
    }
    check(ntasi_agx_async_cancel(
              &scheduler, &fences, tokens[1], &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              terminal.context_cookie == (uintptr_t)21 &&
              !terminal.enqueue_passive_worker &&
              ntasi_agx_async_output_query(
                  &fences, outputs[1], &queried, &signaled) ==
                  NTASI_AGX_ASYNC_OK && signaled,
          "cancel middle terminal-signals visible output without FIFO drift");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, generation, &ready) == NTASI_AGX_ASYNC_OK &&
              ready.submission_token == tokens[0] &&
              ntasi_agx_async_worker_defer(
                  &scheduler, tokens[0], &enqueue) ==
                  NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_worker_take(
                  &scheduler, 1, generation, &ready) ==
                  NTASI_AGX_ASYNC_OK && ready.submission_token == tokens[0] &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, tokens[0], &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              terminal.enqueue_passive_worker,
          "passive worker may defer only before publication");
    check(ntasi_agx_async_worker_take(
              &scheduler, 1, generation, &ready) == NTASI_AGX_ASYNC_OK &&
              ready.submission_token == tokens[2] &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, tokens[2], &terminal) ==
                  NTASI_AGX_ASYNC_OK,
          "cancel preserves remaining FIFO order");
}

static void test_cancel_queued_head_before_blocked_follower(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t blocked = 0, first, second, completion;
    uint32_t generation = 0;
    bool enqueue;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_fence_create(&fences, false, &blocked) ==
              NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
              NTASI_AGX_ASYNC_OK,
          "prepare queued-head cancellation");
    submit = submit_args(1, generation, 50, NULL, 0, NULL, 0);
    check(ntasi_agx_async_accept(&scheduler, &fences, &submit, &first,
                                 &completion, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && enqueue,
          "ready head queues a passive worker");
    submit = submit_args(1, generation, 51, &blocked, 1, NULL, 0);
    check(ntasi_agx_async_accept(&scheduler, &fences, &submit, &second,
                                 &completion, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && !enqueue &&
              ntasi_agx_async_cancel(
                  &scheduler, &fences, first, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              !terminal.enqueue_passive_worker &&
              !scheduler.queues[0].worker_pending,
          "canceling queued head retires stale wake before blocked follower");
    check(ntasi_agx_async_signal(&scheduler, &fences, blocked, &enqueue) ==
                  NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK && ready.submission_token == second &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, second, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_release(&fences, blocked) ==
                  NTASI_AGX_ASYNC_OK,
          "blocked follower receives a fresh wake after dependency signal");
}

static void test_failure_is_mutation_free_and_generation_is_pinned(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    uint64_t missing = UINT64_C(0xdeadbeef), output = 400;
    uint64_t submission_token = 0, completion_token = 0, queried;
    uint32_t generation, next_generation;
    bool enqueue, signaled;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
              NTASI_AGX_ASYNC_OK,
          "open rollback queue");
    submit = submit_args(1, generation, 30, &missing, 1, &output, 1);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &submission_token,
              &completion_token, &enqueue) ==
                  NTASI_AGX_ASYNC_ERR_NOT_FOUND &&
              ntasi_agx_async_output_query(
                  &fences, output, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_ERR_NOT_FOUND &&
              scheduler.queues[0].count == 0,
          "failed accept leaves no output or FIFO mutation");
    check(ntasi_agx_async_queue_close(&scheduler, 1, generation) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &next_generation) ==
                  NTASI_AGX_ASYNC_OK && next_generation != generation,
          "queue reopen advances generation");
    submit = submit_args(1, generation, 31, NULL, 0, NULL, 0);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &submission_token,
              &completion_token, &enqueue) == NTASI_AGX_ASYNC_ERR_STALE,
          "stale queue generation cannot accept persistent work");
}

static void test_imported_output_binding(void)
{
    struct ntasi_agx_async_fence_store fences;
    uint64_t token = 0, snapshot = 0, queried = 0;
    bool signaled = true;

    ntasi_agx_async_fence_store_init(&fences);
    check(ntasi_agx_async_fence_create(&fences, false, &token) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_output_bind(&fences, 500, token) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_release(&fences, token) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_output_snapshot(&fences, 500, &snapshot) ==
                  NTASI_AGX_ASYNC_OK && snapshot == token &&
              ntasi_agx_async_output_query(
                  &fences, 500, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_OK && queried == token && !signaled,
          "adapter-imported binding owns an immutable payload reference");
    check(ntasi_agx_async_fence_release(&fences, snapshot) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_output_unbind(&fences, 500) ==
                  NTASI_AGX_ASYNC_OK,
          "imported binding and snapshots retire independently");
}

static void test_file_close_retirement_gates_async_lifetime(void)
{
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_submit submit;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    uint64_t blocked = 0;
    uint64_t waiting = 0, ready_token = 0, published = 0, completion = 0;
    uint32_t waiting_generation = 0;
    uint32_t ready_generation = 0;
    uint32_t published_generation = 0;
    bool enqueue;

    ntasi_agx_async_fence_store_init(&fences);
    ntasi_agx_async_scheduler_init(&scheduler);
    check(ntasi_agx_async_fence_create(&fences, false, &blocked) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 1, &waiting_generation) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 2, &ready_generation) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 3, &published_generation) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare file-close lifetime queues");

    submit = submit_args(
        1, waiting_generation, 101, &blocked, 1, NULL, 0);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &waiting, &completion,
              &enqueue) == NTASI_AGX_ASYNC_OK && !enqueue &&
              ntasi_agx_async_queue_close(
                  &scheduler, 1, waiting_generation) ==
                  NTASI_AGX_ASYNC_ERR_BUSY &&
              ntasi_agx_async_cancel(
                  &scheduler, &fences, waiting, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_close(
                  &scheduler, 1, waiting_generation) == NTASI_AGX_ASYNC_OK,
          "WAITING close stays busy until reversible work is canceled");

    submit = submit_args(2, ready_generation, 102, NULL, 0, NULL, 0);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &ready_token, &completion,
              &enqueue) == NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_queue_close(
                  &scheduler, 2, ready_generation) ==
                  NTASI_AGX_ASYNC_ERR_BUSY &&
              ntasi_agx_async_cancel(
                  &scheduler, &fences, ready_token, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_close(
                  &scheduler, 2, ready_generation) == NTASI_AGX_ASYNC_OK,
          "READY close stays busy until reversible work is canceled");

    submit = submit_args(
        3, published_generation, 103, NULL, 0, NULL, 0);
    check(ntasi_agx_async_accept(
              &scheduler, &fences, &submit, &published, &completion,
              &enqueue) == NTASI_AGX_ASYNC_OK && enqueue &&
              ntasi_agx_async_worker_take(
                  &scheduler, 3, published_generation, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_worker_publish(
                  &scheduler, published) == NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_cancel(
                  &scheduler, &fences, published, &terminal) ==
                  NTASI_AGX_ASYNC_ERR_BUSY &&
              ntasi_agx_async_queue_close(
                  &scheduler, 3, published_generation) ==
                  NTASI_AGX_ASYNC_ERR_BUSY,
          "PUBLISHED close cannot revoke hardware ownership");
    check(ntasi_agx_async_finish(
              &scheduler, &fences, published, &terminal) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_close(
                  &scheduler, 3, published_generation) == NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_release(&fences, blocked) ==
                  NTASI_AGX_ASYNC_OK,
          "PUBLISHED queue becomes destroyable only after terminal outcome");
}

int main(void)
{
    test_visibility_persistence_and_passive_worker();
    test_strict_fifo_and_cross_queue_wake();
    test_immutable_snapshot_across_output_replacement();
    test_output_dependency_wakes_other_queue();
    test_cancel_middle_and_defer();
    test_cancel_queued_head_before_blocked_follower();
    test_failure_is_mutation_free_and_generation_is_pinned();
    test_imported_output_binding();
    test_file_close_retirement_gates_async_lifetime();
    printf("agx-async-sync: immutable tokens and FIFO scheduling passed\n");
    return 0;
}
