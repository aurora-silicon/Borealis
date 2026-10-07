/* SPDX-License-Identifier: MIT */
/*
 * Host model of the HAL extension's cross-processor line-forwarding queue.
 *
 * AIC2/AIC3 cannot pin a peripheral IRQ to a processor, so hardware may accept
 * one on a CPU whose per-CPU ISR slot for that vector is NULL -- which is what
 * bugchecks Windows with TRAP_CAUSE_UNKNOWN 0x12.  The HAL therefore hands the
 * already-acknowledged token to a processor inside the line's connection
 * affinity via Fast-IPI.  The claim/publish protocol below is transcribed from
 * NtasiPushForwardedLine/NtasiPopForwardedLine/NtasiReclaimForwardedLine; this
 * test pins its ownership invariants, which are what keep an interrupt from
 * being dispatched twice or lost entirely.
 */
#include "../aic_target.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FORWARD_DEPTH 16u
#define MAX_CPUS 32u

#define SLOT_FREE 0
#define SLOT_CLAIM 1
#define SLOT_READY 2

struct slot {
    int32_t state;
    uint32_t raw_event;
    uint32_t flat_irq;
};

static struct slot g_forward[MAX_CPUS][FORWARD_DEPTH];

static void forward_reset(void)
{
    memset(g_forward, 0, sizeof(g_forward));
}

static int push_forwarded(uint32_t target_cpu, uint32_t raw_event,
                          uint32_t flat_irq, uint32_t *slot_index)
{
    uint32_t slot;

    if (target_cpu >= MAX_CPUS || slot_index == NULL)
        return 0;
    for (slot = 0; slot < FORWARD_DEPTH; ++slot) {
        struct slot *entry = &g_forward[target_cpu][slot];

        if (entry->state != SLOT_FREE)
            continue;
        entry->state = SLOT_CLAIM;
        entry->raw_event = raw_event;
        entry->flat_irq = flat_irq;
        entry->state = SLOT_READY;
        *slot_index = slot;
        return 1;
    }
    return 0;
}

static int pop_forwarded(uint32_t cpu, uint32_t *raw_event, uint32_t *flat_irq)
{
    uint32_t slot;

    if (cpu >= MAX_CPUS || raw_event == NULL || flat_irq == NULL)
        return 0;
    for (slot = 0; slot < FORWARD_DEPTH; ++slot) {
        struct slot *entry = &g_forward[cpu][slot];

        if (entry->state != SLOT_READY)
            continue;
        *raw_event = entry->raw_event;
        *flat_irq = entry->flat_irq;
        entry->state = SLOT_FREE;
        return 1;
    }
    return 0;
}

static int reclaim_forwarded(uint32_t cpu, uint32_t slot_index)
{
    struct slot *entry;

    if (cpu >= MAX_CPUS || slot_index >= FORWARD_DEPTH)
        return 0;
    entry = &g_forward[cpu][slot_index];
    if (entry->state != SLOT_READY)
        return 0;
    entry->state = SLOT_FREE;
    return 1;
}

static void test_round_trip(void)
{
    uint32_t slot = UINT32_MAX;
    uint32_t raw = 0;
    uint32_t irq = 0;

    forward_reset();
    /* Exact J414s xHCI event: hardware type 1, physical AIC line 1274. */
    assert(push_forwarded(0, UINT32_C(0x000104fa), UINT32_C(1274), &slot));
    assert(slot == 0);
    assert(pop_forwarded(0, &raw, &irq));
    assert(raw == UINT32_C(0x000104fa));
    assert(irq == UINT32_C(1274));
    /* Exactly one consumer may take an entry. */
    assert(!pop_forwarded(0, &raw, &irq));
    /* A forward is per-target: no other CPU may observe it. */
    assert(!pop_forwarded(1, &raw, &irq));
}

static void test_reclaim_after_failed_wake(void)
{
    uint32_t slot = UINT32_MAX;
    uint32_t raw = 0;
    uint32_t irq = 0;

    forward_reset();
    assert(push_forwarded(4, UINT32_C(0x0001050c), UINT32_C(1292), &slot));
    /* The wake failed and the target has not looked yet: producer takes it
     * back and dispatches locally rather than stranding the line. */
    assert(reclaim_forwarded(4, slot));
    assert(!pop_forwarded(4, &raw, &irq));

    /* If the target already consumed it, the producer must not reclaim it --
     * that is what would dispatch one interrupt twice. */
    forward_reset();
    assert(push_forwarded(4, UINT32_C(0x0001050c), UINT32_C(1292), &slot));
    assert(pop_forwarded(4, &raw, &irq));
    assert(!reclaim_forwarded(4, slot));
}

static void test_depth_is_bounded_and_reusable(void)
{
    uint32_t slot = UINT32_MAX;
    uint32_t raw = 0;
    uint32_t irq = 0;
    uint32_t index;

    forward_reset();
    for (index = 0; index < FORWARD_DEPTH; ++index)
        assert(push_forwarded(2, UINT32_C(0x00010000) + index,
                              UINT32_C(100) + index, &slot));
    /* Full: the producer must fail closed so the caller can fail open to a
     * local dispatch instead of silently overwriting a queued token. */
    assert(!push_forwarded(2, UINT32_C(0xdeadbeef), UINT32_C(999), &slot));
    /* Every queued token is delivered exactly once, and slots are reusable. */
    for (index = 0; index < FORWARD_DEPTH; ++index) {
        assert(pop_forwarded(2, &raw, &irq));
        assert(raw == UINT32_C(0x00010000) + index);
        assert(irq == UINT32_C(100) + index);
    }
    assert(!pop_forwarded(2, &raw, &irq));
    assert(push_forwarded(2, UINT32_C(0x00010001), UINT32_C(1274), &slot));
    assert(pop_forwarded(2, &raw, &irq));
    assert(irq == UINT32_C(1274));
}

static void test_forward_target_is_inside_connection_affinity(void)
{
    const uint64_t j414s_mpidrs[10] = {
        UINT64_C(0x00000), UINT64_C(0x00001), UINT64_C(0x00002),
        UINT64_C(0x00003), UINT64_C(0x10100), UINT64_C(0x10101),
        UINT64_C(0x10102), UINT64_C(0x10200), UINT64_C(0x10201),
        UINT64_C(0x10202),
    };
    uint32_t allowed = 0;
    uint32_t cpu;

    /*
     * End-to-end admission: XHC2 is connected to P-cluster 0x101 (mask 0x70).
     * Whichever core AIC2 picks, the chosen dispatch CPU must be one Windows
     * actually installed the ISR on.
     */
    assert(ntasi_aic_target_resolve_mask(
               NTASI_AIC_TARGET_LOGICAL_CLUSTERED, UINT32_C(0x1010),
               UINT32_C(0x7), j414s_mpidrs, UINT32_C(0x3ff), 0, 10,
               &allowed) == NTASI_AIC_TARGET_OK);
    assert(allowed == UINT32_C(0x70));
    for (cpu = 0; cpu < 10; ++cpu) {
        uint32_t target = UINT32_MAX;
        int decision = ntasi_aic_forward_select(allowed, UINT32_C(0x3ff), cpu,
                                                &target);

        if ((allowed & (UINT32_C(1) << cpu)) != 0) {
            assert(decision == NTASI_AIC_FORWARD_LOCAL);
            continue;
        }
        assert(decision == NTASI_AIC_FORWARD_REMOTE);
        assert((allowed & (UINT32_C(1) << target)) != 0);
        assert(target != cpu);
    }
}

int main(void)
{
    test_round_trip();
    test_reclaim_after_failed_wake();
    test_depth_is_bounded_and_reusable();
    test_forward_target_is_inside_connection_affinity();
    puts("aic_forward_queue: forwarding ownership and admission passed");
    return 0;
}
