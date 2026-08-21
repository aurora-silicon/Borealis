/* SPDX-License-Identifier: MIT */
#include "agxw_cdd_copy.h"

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

#define THREAD_COUNT 8u
#define ITERATIONS_PER_THREAD 25000u

static void *plan_worker(void *opaque)
{
    uintptr_t seed = (uintptr_t)opaque;
    uint32_t iteration;

    for (iteration = 0u; iteration < ITERATIONS_PER_THREAD; iteration++) {
        struct agxw_cdd_linear_plan plan;
        uint64_t bytes = UINT64_C(23756544) +
                         (uint64_t)((seed + iteration) & 4095u);

        assert(agxw_cdd_linear_plan(bytes, &plan) == 0);
        assert(plan.batch_count == 3u);
        assert(plan.mapping_count == 6u);
    }
    return NULL;
}

int main(void)
{
    struct agxw_cdd_linear_plan plan;
    struct agxw_cdd_rect_plan rect_plan;
    pthread_t threads[THREAD_COUNT];
    uint32_t mappings;
    uint32_t index;

    assert(agxw_cdd_linear_plan(UINT64_C(23756544), &plan) == 0);
    assert(plan.batch_count == 3u);
    assert(plan.mapping_count == 6u);
    /* The captured implementation did two mappings for each of 1964 rows.
     * The bounded route performs six: a 654x reduction, with no page loop. */
    assert((1964u * 2u) / plan.mapping_count >= 650u);
    assert(agxw_cdd_linear_plan(AGXW_CDD_COPY_MAX_BYTES, &plan) == 0);
    assert(plan.batch_count == AGXW_CDD_COPY_MAX_BATCHES);
    assert(agxw_cdd_linear_plan(AGXW_CDD_COPY_MAX_BYTES + 1u, &plan) != 0);
    assert(agxw_cdd_linear_plan(0u, &plan) != 0);
    assert(agxw_cdd_linear_plan_offsets(
               UINT64_C(23756544), 31u, 63u, &plan) == 0);
    assert(plan.batch_count == 3u);
    assert(agxw_cdd_linear_plan_offsets(
               AGXW_CDD_COPY_MAX_BYTES, 1u, 0u, &plan) != 0);

    assert(agxw_cdd_batch_chunk(AGXW_CDD_COPY_BATCH_BYTES, 0u, 0u) ==
           AGXW_CDD_COPY_BATCH_BYTES);
    assert(agxw_cdd_batch_chunk(AGXW_CDD_COPY_BATCH_BYTES, 31u, 63u) ==
           AGXW_CDD_COPY_BATCH_BYTES - 63u);
    assert(agxw_cdd_batch_chunk(1u, 4096u, 0u) == 0u);

    /* The live 0.1.676 handoff shape: 81x84 pixels at a 3024-pixel
     * fullscreen pitch.  It previously estimated 168 row mappings and was
     * rejected.  The strided plan maps its 62-page destination span once and
     * bounds the remaining source-alias work at 86 spans. */
    assert(agxw_cdd_rect_plan(
               0u, 3024u * 4u, 0u, 3024u * 4u,
               81u * 4u, 84u, &rect_plan) == 0);
    assert(rect_plan.destination_page_base == 0u);
    assert(rect_plan.destination_page_count == 62u);
    assert(rect_plan.source_alias_spans == 86u);
    assert(rect_plan.destination_span_bytes == 1004292u);
    assert(agxw_cdd_rect_plan(
               0u, 3024u * 4u, 0u, 3024u * 4u,
               3024u * 4u, 1964u, &rect_plan) != 0);
    assert(agxw_cdd_rect_plan(
               UINT64_MAX - 8u, 16u, 0u, 16u,
               16u, 2u, &rect_plan) != 0);
    assert(agxw_cdd_rect_plan(
               0u, 16u, 0u, 16u, 32u, 2u, &rect_plan) != 0);

    mappings = 0u;
    assert(agxw_cdd_row_map_count_add(16u, 512u, 2u, &mappings) == 0);
    assert(mappings == 32u);
    assert(agxw_cdd_row_map_count_add(48u, 512u, 2u, &mappings) == 0);
    assert(mappings == AGXW_CDD_COPY_MAX_ROW_MAPS);
    assert(agxw_cdd_row_map_count_add(1u, 1u, 2u, &mappings) != 0);
    mappings = 0u;
    assert(agxw_cdd_row_map_count_add(1964u, 3024u * 4u, 2u,
                                      &mappings) != 0);

    assert(agxw_cdd_choose_content_authority(1, 1) ==
           AGXW_CDD_AUTHORITY_ALIAS);
    assert(agxw_cdd_choose_content_authority(0, 1) ==
           AGXW_CDD_AUTHORITY_GPU);
    assert(agxw_cdd_choose_content_authority(0, 0) ==
           AGXW_CDD_AUTHORITY_PRESERVE);

    assert(!agxw_cdd_qpc_budget_expired(100u, 149u, 1000u, 50000u));
    assert(agxw_cdd_qpc_budget_expired(100u, 150u, 1000u, 50000u));
    assert(agxw_cdd_qpc_budget_expired(100u, 99u, 1000u, 50000u));

    /* The planner is immutable/reentrant. Exercise it from enough concurrent
     * callers to catch hidden global state or torn output under sanitizers. */
    for (index = 0u; index < THREAD_COUNT; index++)
        assert(pthread_create(&threads[index], NULL, plan_worker,
                              (void *)(uintptr_t)index) == 0);
    for (index = 0u; index < THREAD_COUNT; index++)
        assert(pthread_join(threads[index], NULL) == 0);

    puts("agxw_cdd_copy: ok");
    return 0;
}
