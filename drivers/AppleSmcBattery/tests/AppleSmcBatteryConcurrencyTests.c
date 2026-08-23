/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

/*
 * Host tests for the reentrancy the parallel I/O queue now depends on.
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * AppleSmcBattery.sys used to create its default queue with
 * WdfIoQueueDispatchSequential.  That was wrong in a way that hung the whole
 * machine: battc completes the underlying WDM IRP itself, so the WDFREQUEST is
 * never handed back to KMDF, so a sequential queue stops dispatching after the
 * FIRST battery IOCTL.  The caller blocks forever, and because a battery's
 * callers include drivers enumerating GUID_DEVICE_BATTERY from inside an
 * IoRegisterPlugPlayNotification callback -- delivered while the kernel holds
 * the PnP notification ERESOURCE exclusive -- all PnP enumeration stops and the
 * boot never finishes.  Measured on J414s: every CPU idle, CAD.sys stuck at
 * DeviceNodeInitialized, nothing enumerated after it.
 *
 * The queue is now WdfIoQueueDispatchParallel, which means two battc IOCTLs can
 * genuinely run at the same time on different processors.  Everything they
 * reach must therefore be safe to run concurrently.  Two halves:
 *
 *   1. The mutable state (Report/Publishable/Tag/Notify) is guarded by
 *      Context->Lock in AppleSmcBattery.c.  Not testable here: that file needs
 *      the WDK.  The source guard in run-host-tests.sh covers the queue
 *      configuration itself.
 *   2. The DECODERS the class callbacks run -- AppleSmcBatteryCore.c and
 *      AppleSmcBatteryPlan.c -- must be pure functions over caller-supplied
 *      storage, holding no file-scope mutable state and no cache.  That IS
 *      testable here, and it is what this file pins.
 *
 * The test is a differential one rather than a smoke test: a single-threaded
 * reference is computed first, then N threads recompute the same cases in an
 * interleaved order and every byte of every result is compared against the
 * reference.  A hidden static would show up as a mismatch, not merely as a
 * crash, and the run-host-tests.sh ThreadSanitizer variant turns a benign-
 * looking data race into a hard failure as well.
 *
 * Note what is NOT claimed: this cannot prove the driver is free of races,
 * only that the offline decode surface introduces none.  The lock discipline
 * around Context->Report is argued in AppleSmcBattery.c and reviewed there.
 */

#include "../AppleSmcBatteryCore.h"
#include "../AppleSmcBatteryPlan.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                      \
        }                                                                    \
    } while (0)

#define CASE_COUNT   64u
#define THREAD_COUNT 8u
#define ITERATIONS   256u

/*
 * One evaluation of the whole read-side surface: everything a QueryStatus or
 * QueryInformation callback can end up running while another one runs.
 */
struct case_result {
    struct ntasi_smc_battery_report report;
    bool publishable;
    uint32_t interval_ms;
    bool changed_from_zero;
    uint32_t charge_state;
};

/*
 * Deterministic pseudo-random payloads.  A fixed seed, so a failure is
 * reproducible, and no shared generator state -- each case is derived from its
 * own index so threads never have to coordinate.
 */
static uint32_t case_word(uint32_t index, uint32_t salt)
{
    uint32_t x = index * 0x9E3779B9u + salt * 0x85EBCA6Bu + 0x2545F491u;

    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

/*
 * Build case `index` by feeding the whole catalogue with payloads derived from
 * the index.  This exercises the real ingest/derive path rather than a
 * hand-built sample, so a decoder that cached anything per key would be caught.
 */
static void build_sample(uint32_t index, struct ntasi_smc_battery_sample *out)
{
    size_t entry_index;

    ntasi_smc_battery_sample_init(out);
    for (entry_index = 0; entry_index < ntasi_smc_battery_plan_count();
         entry_index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(entry_index);
        uint8_t raw[8];
        uint32_t word;
        unsigned byte;

        if (entry == NULL)
            continue;
        word = case_word(index, (uint32_t)entry_index);
        for (byte = 0; byte < sizeof(raw); byte++)
            raw[byte] = (uint8_t)(word >> ((byte % 4u) * 8u));
        /* Half the cases drop every third key, so unpublishable reports and
         * the "required key missing" path are covered too. */
        if ((index & 1u) != 0u && (entry_index % 3u) == 0u)
            continue;
        (void)ntasi_smc_battery_ingest(out, entry->key, raw, entry->size);
    }
}

static void evaluate_case(uint32_t index, struct case_result *out)
{
    struct ntasi_smc_battery_sample sample;
    struct ntasi_smc_battery_report zero;

    memset(out, 0, sizeof(*out));
    build_sample(index, &sample);

    ntasi_smc_battery_derive(&sample, &out->report);
    out->publishable = ntasi_smc_battery_report_is_publishable(&out->report);
    out->interval_ms =
        ntasi_smc_battery_poll_interval_ms(&out->report, out->publishable);
    out->charge_state = (uint32_t)ntasi_smc_battery_charge_state(&sample);

    ntasi_smc_battery_derive(NULL, &zero);
    out->changed_from_zero = ntasi_smc_battery_status_changed(
        &zero, &out->report, NTASI_SMC_BATTERY_CAPACITY_GRANULARITY_MWH);
}

/*
 * `reference` is written once before any thread starts and only read after
 * that, so it needs no lock: the threads never write to it.  `mismatches` is
 * per-thread and folded in by the joiner for the same reason.
 */
static struct case_result reference[CASE_COUNT];

struct worker_arg {
    uint32_t id;
    uint32_t mismatches;
    uint32_t evaluations;
};

static void *worker(void *raw_arg)
{
    struct worker_arg *arg = raw_arg;
    uint32_t iteration;

    for (iteration = 0; iteration < ITERATIONS; iteration++) {
        struct case_result mine;
        /* Each thread walks the case list from a different offset and in a
         * different stride, so no two threads are ever in lockstep. */
        uint32_t index =
            (arg->id * 7u + iteration * (1u + (arg->id % 5u))) % CASE_COUNT;

        evaluate_case(index, &mine);
        arg->evaluations++;
        if (memcmp(&mine, &reference[index], sizeof(mine)) != 0)
            arg->mismatches++;
    }
    return NULL;
}

static void test_decode_surface_is_reentrant(void)
{
    pthread_t threads[THREAD_COUNT];
    struct worker_arg args[THREAD_COUNT];
    uint32_t index;
    uint32_t started = 0;
    uint32_t mismatches = 0;
    uint32_t evaluations = 0;

    for (index = 0; index < CASE_COUNT; index++)
        evaluate_case(index, &reference[index]);

    /* The cases must not be degenerate: if every report were identical, a
     * mismatch could not be detected at all.  Pin that first. */
    {
        uint32_t distinct = 0;
        for (index = 1; index < CASE_COUNT; index++) {
            if (memcmp(&reference[index], &reference[0],
                       sizeof(reference[0])) != 0)
                distinct++;
        }
        CHECK(distinct >= CASE_COUNT / 2u);
    }

    /* And they must cover both sides of the publication gate, since the two
     * sides take different paths through derive() and the plan. */
    {
        uint32_t publishable = 0;
        for (index = 0; index < CASE_COUNT; index++) {
            if (reference[index].publishable)
                publishable++;
        }
        CHECK(publishable > 0);
        CHECK(publishable < CASE_COUNT);
    }

    for (index = 0; index < THREAD_COUNT; index++) {
        args[index].id = index;
        args[index].mismatches = 0;
        args[index].evaluations = 0;
        if (pthread_create(&threads[index], NULL, worker, &args[index]) != 0)
            break;
        started++;
    }
    CHECK(started == THREAD_COUNT);

    for (index = 0; index < started; index++) {
        (void)pthread_join(threads[index], NULL);
        mismatches += args[index].mismatches;
        evaluations += args[index].evaluations;
    }

    CHECK(evaluations == started * ITERATIONS);
    if (mismatches != 0)
        printf("FAIL %u concurrent evaluation(s) disagreed with the "
               "single-threaded reference\n", mismatches);
    CHECK(mismatches == 0);
}

/*
 * The plan catalogue is `static const` and is read by both the poll thread and
 * (indirectly, through the decoder's width checks) the IOCTL path.  Pin that
 * the accessors hand back the same pointer every time: a lazily built or
 * rebuilt table would be a shared write nobody guards.
 */
static void test_plan_accessors_are_stable(void)
{
    const struct ntasi_smc_battery_key *first;
    size_t count;
    size_t index;

    count = ntasi_smc_battery_plan_count();
    CHECK(count == ntasi_smc_battery_plan_count());
    CHECK(count > 0);

    first = ntasi_smc_battery_plan_at(0);
    CHECK(first != NULL);
    CHECK(first == ntasi_smc_battery_plan_at(0));

    for (index = 0; index < count; index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);

        CHECK(entry != NULL);
        if (entry == NULL)
            continue;
        CHECK(entry == ntasi_smc_battery_plan_at(index));
        CHECK(entry == ntasi_smc_battery_plan_find(entry->key));
    }
}

int main(void)
{
    test_plan_accessors_are_stable();
    test_decode_surface_is_reentrant();

    if (failures != 0) {
        printf("AppleSmcBatteryConcurrency: %d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("AppleSmcBatteryConcurrency: decode surface is reentrant under "
           "%u threads x %u iterations\n", THREAD_COUNT, ITERATIONS);
    return EXIT_SUCCESS;
}
