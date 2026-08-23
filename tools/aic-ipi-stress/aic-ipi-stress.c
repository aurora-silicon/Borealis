/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Cross-CPU page-table shootdown stress for Windows ARM64 native-AIC bring-up.
 *
 * Every worker is pinned to a distinct logical processor and continuously
 * reads one byte from every page in a shared allocation. Each worker also
 * toggles a disjoint stripe between read-only and read/write. Both protection
 * states permit the readers, while every transition forces Windows to publish
 * PTE changes and invalidate translations held by the other processors.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MAX_WORKERS 64u
#define DEFAULT_WORKERS 10u
#define DEFAULT_SECONDS 300u
#define DEFAULT_MIB 80u
#define PAGE_BYTES 4096u

struct worker_state {
    HANDLE thread;
    uint32_t index;
    uint8_t *stripe;
    SIZE_T stripe_bytes;
    volatile LONG64 passes;
    volatile LONG64 protect_calls;
    volatile LONG64 heartbeat_ms;
    volatile LONG error;
    volatile LONG64 checksum;
};

static uint8_t *g_region;
static SIZE_T g_region_bytes;
static volatile LONG g_stop;

static DWORD WINAPI
worker_main(void *argument)
{
    struct worker_state *state = (struct worker_state *)argument;
    DWORD_PTR affinity = (DWORD_PTR)1u << state->index;
    uint64_t checksum = 0;

    if (SetThreadAffinityMask(GetCurrentThread(), affinity) == 0) {
        state->error = (LONG)GetLastError();
        InterlockedExchange(&g_stop, 1);
        return 1;
    }

    InterlockedExchange64(&state->heartbeat_ms, (LONG64)GetTickCount64());
    while (InterlockedCompareExchange(&g_stop, 0, 0) == 0) {
        SIZE_T offset;
        DWORD old_protect;

        for (offset = 0; offset < g_region_bytes; offset += PAGE_BYTES)
            checksum += *(volatile uint8_t *)(g_region + offset);

        if (!VirtualProtect(state->stripe, state->stripe_bytes,
                            PAGE_READONLY, &old_protect)) {
            state->error = (LONG)GetLastError();
            InterlockedExchange(&g_stop, 1);
            break;
        }
        InterlockedIncrement64(&state->protect_calls);

        if (!VirtualProtect(state->stripe, state->stripe_bytes,
                            PAGE_READWRITE, &old_protect)) {
            state->error = (LONG)GetLastError();
            InterlockedExchange(&g_stop, 1);
            break;
        }
        InterlockedIncrement64(&state->protect_calls);
        InterlockedExchange64(&state->checksum, (LONG64)checksum);
        InterlockedIncrement64(&state->passes);
        InterlockedExchange64(&state->heartbeat_ms,
                              (LONG64)GetTickCount64());
    }

    return state->error == 0 ? 0 : 1;
}

static uint32_t
parse_u32(const char *text, uint32_t fallback)
{
    char *end = NULL;
    unsigned long value;

    if (text == NULL || text[0] == '\0')
        return fallback;
    value = strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value > UINT32_MAX)
        return fallback;
    return (uint32_t)value;
}

int
main(int argc, char **argv)
{
    uint32_t seconds = argc > 1 ? parse_u32(argv[1], DEFAULT_SECONDS)
                                : DEFAULT_SECONDS;
    uint32_t workers = argc > 2 ? parse_u32(argv[2], DEFAULT_WORKERS)
                                : DEFAULT_WORKERS;
    uint32_t mib = argc > 3 ? parse_u32(argv[3], DEFAULT_MIB)
                            : DEFAULT_MIB;
    struct worker_state states[MAX_WORKERS] = {0};
    SIZE_T stripe_bytes;
    uint64_t started;
    uint32_t i;
    int result = 0;

    if (seconds == 0 || workers == 0 || workers > MAX_WORKERS || mib == 0) {
        fprintf(stderr, "usage: %s [seconds>0] [workers=1..64] [MiB>0]\n",
                argv[0]);
        return 2;
    }
    if (workers > (uint32_t)(sizeof(DWORD_PTR) * 8u)) {
        fprintf(stderr, "worker count exceeds one processor group\n");
        return 2;
    }

    stripe_bytes = ((SIZE_T)mib * 1024u * 1024u) / workers;
    stripe_bytes &= ~(SIZE_T)(PAGE_BYTES - 1u);
    if (stripe_bytes == 0) {
        fprintf(stderr, "allocation is too small for worker count\n");
        return 2;
    }
    g_region_bytes = stripe_bytes * workers;
    g_region = (uint8_t *)VirtualAlloc(NULL, g_region_bytes,
                                       MEM_RESERVE | MEM_COMMIT,
                                       PAGE_READWRITE);
    if (g_region == NULL) {
        fprintf(stderr, "VirtualAlloc failed: %lu\n", GetLastError());
        return 1;
    }
    for (SIZE_T offset = 0; offset < g_region_bytes; offset += PAGE_BYTES)
        g_region[offset] = (uint8_t)(offset / PAGE_BYTES);

    printf("AIC_IPI_STRESS_START seconds=%" PRIu32 " workers=%" PRIu32
           " bytes=%" PRIuPTR " stripe=%" PRIuPTR "\n",
           seconds, workers, (uintptr_t)g_region_bytes,
           (uintptr_t)stripe_bytes);
    fflush(stdout);

    for (i = 0; i < workers; i++) {
        states[i].index = i;
        states[i].stripe = g_region + (SIZE_T)i * stripe_bytes;
        states[i].stripe_bytes = stripe_bytes;
        states[i].thread = CreateThread(NULL, 0, worker_main, &states[i], 0,
                                        NULL);
        if (states[i].thread == NULL) {
            fprintf(stderr, "CreateThread[%" PRIu32 "] failed: %lu\n", i,
                    GetLastError());
            result = 1;
            InterlockedExchange(&g_stop, 1);
            workers = i;
            break;
        }
    }

    started = GetTickCount64();
    while (result == 0 && InterlockedCompareExchange(&g_stop, 0, 0) == 0) {
        uint64_t now = GetTickCount64();
        LONG64 total_passes = 0;
        LONG64 oldest_heartbeat = (LONG64)now;

        if (now - started >= (uint64_t)seconds * 1000u)
            break;
        for (i = 0; i < workers; i++) {
            LONG64 heartbeat = InterlockedCompareExchange64(
                &states[i].heartbeat_ms, 0, 0);
            LONG error = InterlockedCompareExchange(&states[i].error, 0, 0);

            total_passes += InterlockedCompareExchange64(
                &states[i].passes, 0, 0);
            if (heartbeat != 0 && heartbeat < oldest_heartbeat)
                oldest_heartbeat = heartbeat;
            if (error != 0) {
                fprintf(stderr, "worker[%" PRIu32 "] error=%ld\n", i,
                        error);
                result = 1;
            }
        }
        printf("AIC_IPI_STRESS_PROGRESS elapsed_ms=%" PRIu64
               " passes=%" PRId64 " oldest_heartbeat_age_ms=%" PRIu64
               "\n", now - started, total_passes,
               now - (uint64_t)oldest_heartbeat);
        fflush(stdout);
        Sleep(1000);
    }

    InterlockedExchange(&g_stop, 1);
    for (i = 0; i < workers; i++) {
        DWORD wait = WaitForSingleObject(states[i].thread, 15000);
        DWORD exit_code = 0;

        if (wait != WAIT_OBJECT_0 ||
            !GetExitCodeThread(states[i].thread, &exit_code) ||
            exit_code != 0) {
            fprintf(stderr, "worker[%" PRIu32 "] did not exit cleanly: "
                    "wait=%lu exit=%lu error=%ld\n", i, wait, exit_code,
                    states[i].error);
            result = 1;
        }
        printf("worker=%" PRIu32 " passes=%" PRId64
               " protect_calls=%" PRId64 " checksum=%" PRId64 "\n",
               i, states[i].passes, states[i].protect_calls,
               states[i].checksum);
        CloseHandle(states[i].thread);
    }
    VirtualFree(g_region, 0, MEM_RELEASE);

    if (result == 0)
        printf("AIC_IPI_STRESS_PASS workers=%" PRIu32
               " seconds=%" PRIu32 "\n", workers, seconds);
    else
        printf("AIC_IPI_STRESS_FAIL\n");
    return result;
}
