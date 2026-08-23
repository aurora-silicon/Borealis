/* SPDX-License-Identifier: MIT */
#include "agx_heap.h"

#include <limits.h>
#include <string.h>

static bool is_power_of_two(uint64_t value)
{
    return value != 0 && (value & (value - 1u)) == 0;
}

static bool align_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t mask = alignment - 1u;

    if (value > UINT64_MAX - mask)
        return false;
    *out = (value + mask) & ~mask;
    return true;
}

static bool add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b)
        return false;
    *out = a + b;
    return true;
}

static bool token_equal(struct ntasi_agx_heap_token a,
                        struct ntasi_agx_heap_token b)
{
    return a.slot == b.slot && a.generation == b.generation;
}

static int node_for_token(const struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token,
                          const struct ntasi_agx_heap_node **out)
{
    const struct ntasi_agx_heap_node *node;

    if (heap == NULL || token.slot >= NTASI_AGX_HEAP_MAX_NODES ||
        token.reserved != 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    node = &heap->nodes[token.slot];
    if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
        node->generation != token.generation)
        return NTASI_AGX_HEAP_ERR_STALE;
    if (out != NULL)
        *out = node;
    return NTASI_AGX_HEAP_OK;
}

static void node_free(struct ntasi_agx_heap_node *node)
{
    uint32_t generation = node->generation + 1u;

    if (generation == 0)
        generation = 1;
    memset(node, 0, sizeof(*node));
    node->generation = generation;
}

static void bump_lifecycle_epoch(struct ntasi_agx_heap *heap)
{
    heap->lifecycle_epoch++;
    if (heap->lifecycle_epoch == 0)
        heap->lifecycle_epoch = 1;
}

int ntasi_agx_heap_init(struct ntasi_agx_heap *heap,
                        const struct ntasi_agx_heap_config *config)
{
    uint32_t i;

    if (heap == NULL || config == NULL || config->base >= config->end ||
        !is_power_of_two(config->page_size) ||
        !is_power_of_two(config->min_alignment) ||
        config->block_size == 0 ||
        (config->base & (config->page_size - 1u)) != 0 ||
        (config->end & (config->page_size - 1u)) != 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;

    /* This object contains 128 blocks and 512 nodes.  A temporary copy makes
     * MSVC reserve roughly 27 KiB on the kernel stack for every initializer,
     * and this function is nested inside ntasi_agx_heap_set_init().  Validate
     * all inputs first, then initialize the caller-owned pool object in place.
     */
    memset(heap, 0, sizeof(*heap));
    heap->config = *config;
    if (heap->config.block_size < heap->config.min_alignment)
        heap->config.block_size = heap->config.min_alignment;
    heap->top = config->base;
    heap->next_reservation_sequence = 1;
    heap->next_quarantine_sequence = 1;
    heap->lifecycle_epoch = 1;
    for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++)
        heap->nodes[i].generation = 1;
    return NTASI_AGX_HEAP_OK;
}

static bool node_occupies(const struct ntasi_agx_heap_node *node,
                          uint16_t block)
{
    return node->state != NTASI_AGX_HEAP_NODE_FREE && node->block == block;
}

static bool find_best_gap(const struct ntasi_agx_heap *heap, uint64_t size,
                          uint64_t alignment, uint64_t *dva_out,
                          uint16_t *block_out, uint64_t *node_scans_out,
                          uint64_t *gap_scans_out)
{
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_dva = 0;
    uint64_t node_scans = 0;
    uint64_t gap_scans = 0;
    bool census = node_scans_out != NULL && gap_scans_out != NULL;
    uint16_t best_block = 0;
    uint32_t b;

    for (b = 0; b < heap->block_count; b++) {
        uint64_t cursor = heap->blocks[b].dva;
        uint64_t block_end = cursor + heap->blocks[b].size;

        for (;;) {
            uint64_t next_start = block_end;
            uint64_t next_end = block_end;
            uint64_t candidate;
            uint64_t candidate_end;
            uint32_t i;

            if (census) {
                gap_scans++;
                node_scans += NTASI_AGX_HEAP_MAX_NODES;
            }

            for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
                const struct ntasi_agx_heap_node *node = &heap->nodes[i];

                if (!node_occupies(node, (uint16_t)b) || node->dva < cursor)
                    continue;
                if (node->dva < next_start) {
                    next_start = node->dva;
                    next_end = node->dva + node->size;
                }
            }

            if (!align_up(cursor, alignment, &candidate) ||
                !add_u64(candidate, size, &candidate_end))
                goto fail;
            if (candidate_end <= next_start) {
                uint64_t waste = next_start - candidate_end;
                if (waste < best_waste) {
                    best_waste = waste;
                    best_dva = candidate;
                    best_block = (uint16_t)b;
                }
            }
            if (next_start == block_end)
                break;
            cursor = next_end;
        }
    }

    if (best_waste == UINT64_MAX)
        goto fail;
    *dva_out = best_dva;
    *block_out = best_block;
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return true;

fail:
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return false;
}

/* GPU-only Asahi heaps are one contiguous GPU VA range: backing-object
 * boundaries are deliberately invisible, and allocations may straddle them.
 * CPU-mapped heaps instead use find_best_gap(), whose per-block search models
 * the guard nodes needed because their CPU VAs are not contiguous. */
static bool find_best_gpu_gap(const struct ntasi_agx_heap *heap, uint64_t size,
                              uint64_t alignment, uint64_t *dva_out,
                              uint64_t *node_scans_out,
                              uint64_t *gap_scans_out)
{
    uint64_t cursor = heap->config.base;
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_dva = 0;
    uint64_t node_scans = 0;
    uint64_t gap_scans = 0;
    bool census = node_scans_out != NULL && gap_scans_out != NULL;

    for (;;) {
        uint64_t next_start = heap->config.end;
        uint64_t next_end = heap->config.end;
        uint64_t candidate;
        uint64_t candidate_end;
        uint32_t i;

        if (census) {
            gap_scans++;
            node_scans += NTASI_AGX_HEAP_MAX_NODES;
        }

        for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
            const struct ntasi_agx_heap_node *node = &heap->nodes[i];

            if (node->state == NTASI_AGX_HEAP_NODE_FREE || node->dva < cursor)
                continue;
            if (node->dva < next_start) {
                next_start = node->dva;
                next_end = node->dva + node->size;
            }
        }
        if (!align_up(cursor, alignment, &candidate) ||
            !add_u64(candidate, size, &candidate_end))
            goto fail;
        if (candidate_end <= next_start) {
            uint64_t waste = next_start - candidate_end;

            if (waste < best_waste) {
                best_waste = waste;
                best_dva = candidate;
            }
        }
        if (next_start == heap->config.end)
            break;
        cursor = next_end;
    }

    if (best_waste == UINT64_MAX)
        goto fail;
    *dva_out = best_dva;
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return true;

fail:
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return false;
}

static uint16_t block_for_dva(const struct ntasi_agx_heap *heap, uint64_t dva)
{
    uint32_t i;

    for (i = 0; i < heap->block_count; i++) {
        uint64_t end = heap->blocks[i].dva + heap->blocks[i].size;

        if (dva >= heap->blocks[i].dva && dva < end)
            return (uint16_t)i;
    }
    return (uint16_t)heap->block_count;
}

int ntasi_agx_heap_reserve(struct ntasi_agx_heap *heap, uint64_t size,
                           uint64_t alignment,
                           struct ntasi_agx_heap_allocation *out)
{
    struct ntasi_agx_heap_allocation allocation;
    struct ntasi_agx_heap_node *node;
    uint64_t use_alignment;
    uint64_t reserved_size;
    uint64_t dva;
    uint64_t node_scans = 0;
    uint64_t gap_scans = 0;
    uint16_t block;
    uint32_t slot;
    bool needs_growth;

    if (heap == NULL || out == NULL || size == 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    if (heap->reserve_census)
        heap->reserve_calls++;
    if (heap->next_reservation_sequence == UINT64_MAX)
        return NTASI_AGX_HEAP_ERR_CAPACITY;
    use_alignment = alignment == 0 ? heap->config.min_alignment : alignment;
    if (!is_power_of_two(use_alignment))
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    if (use_alignment < heap->config.min_alignment)
        use_alignment = heap->config.min_alignment;
    if (!align_up(size, use_alignment, &reserved_size))
        return NTASI_AGX_HEAP_ERR_RANGE;

    for (slot = 0; slot < NTASI_AGX_HEAP_MAX_NODES; slot++) {
        if (heap->nodes[slot].state == NTASI_AGX_HEAP_NODE_FREE)
            break;
    }
    if (heap->reserve_census) {
        heap->reserve_free_slot_scans +=
            slot == NTASI_AGX_HEAP_MAX_NODES ? slot : slot + 1u;
    }
    if (slot == NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_HEAP_ERR_CAPACITY;

    if (!heap->config.cpu_mapped) {
        uint64_t allocation_end;

        if (!find_best_gpu_gap(
                heap, reserved_size, use_alignment, &dva,
                heap->reserve_census ? &node_scans : NULL,
                heap->reserve_census ? &gap_scans : NULL) ||
            !add_u64(dva, reserved_size, &allocation_end))
            goto reserve_capacity;
        block = block_for_dva(heap, dva);
        needs_growth = allocation_end > heap->top;
    } else if (!find_best_gap(
                   heap, reserved_size, use_alignment, &dva, &block,
                   heap->reserve_census ? &node_scans : NULL,
                   heap->reserve_census ? &gap_scans : NULL)) {
        if (!align_up(heap->top, use_alignment, &dva))
            goto reserve_capacity;
        block = (uint16_t)heap->block_count;
        needs_growth = true;
    } else {
        needs_growth = false;
    }
    if (heap->reserve_census) {
        heap->reserve_node_scans += node_scans;
        heap->reserve_gap_scans += gap_scans;
    }

    if (needs_growth) {
        uint64_t candidate = dva;
        uint64_t candidate_end;
        uint64_t required;
        uint64_t mapped_size;
        uint64_t mapped_end;
        uint64_t new_top;
        uint64_t guard = 0;

        if (heap->config.cpu_mapped) {
            guard = heap->config.page_size;
            if (guard < heap->config.min_alignment)
                guard = heap->config.min_alignment;
        }
        if (heap->block_count >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            !add_u64(candidate, reserved_size, &candidate_end) ||
            (heap->config.cpu_mapped && candidate < heap->top) ||
            candidate_end > heap->config.end)
            return NTASI_AGX_HEAP_ERR_CAPACITY;
        required = candidate_end - heap->top;
        if (required < heap->config.block_size)
            required = heap->config.block_size;
        if (!align_up(required, heap->config.page_size, &mapped_size) ||
            !add_u64(heap->top, mapped_size, &mapped_end) ||
            !add_u64(mapped_end, guard, &new_top) ||
            new_top > heap->config.end)
            return NTASI_AGX_HEAP_ERR_CAPACITY;

        heap->blocks[heap->block_count].dva = heap->top;
        heap->blocks[heap->block_count].size = mapped_size;
        heap->block_count++;
        heap->top = new_top;
    }

    node = &heap->nodes[slot];
    node->dva = dva;
    node->size = reserved_size;
    node->real_size = size;
    node->reservation_sequence = heap->next_reservation_sequence++;
    node->quarantine_sequence = 0;
    node->block = block;
    node->state = NTASI_AGX_HEAP_NODE_RESERVED;
    heap->allocated_bytes += size;
    heap->active_count++;

    memset(&allocation, 0, sizeof(allocation));
    allocation.token.slot = (uint16_t)slot;
    allocation.token.generation = node->generation;
    allocation.dva = dva;
    allocation.size = reserved_size;
    allocation.real_size = size;
    allocation.block = block;
    *out = allocation;
    return NTASI_AGX_HEAP_OK;

reserve_capacity:
    if (heap->reserve_census) {
        heap->reserve_node_scans += node_scans;
        heap->reserve_gap_scans += gap_scans;
    }
    return NTASI_AGX_HEAP_ERR_CAPACITY;
}

int ntasi_agx_heap_checkpoint(
    const struct ntasi_agx_heap *heap,
    struct ntasi_agx_heap_checkpoint *out)
{
    struct ntasi_agx_heap_checkpoint checkpoint;

    if (heap == NULL || out == NULL)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    memset(&checkpoint, 0, sizeof(checkpoint));
    checkpoint.top = heap->top;
    checkpoint.reservation_sequence = heap->next_reservation_sequence;
    checkpoint.lifecycle_epoch = heap->lifecycle_epoch;
    checkpoint.block_count = heap->block_count;
    *out = checkpoint;
    return NTASI_AGX_HEAP_OK;
}

static int validate_token_set(const struct ntasi_agx_heap *heap,
                              const struct ntasi_agx_heap_token *tokens,
                              uint32_t count, uint8_t required_state)
{
    uint32_t i;
    uint32_t j;

    if (heap == NULL || (count != 0 && tokens == NULL) ||
        count > NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    for (i = 0; i < count; i++) {
        const struct ntasi_agx_heap_node *node;
        int rc = node_for_token(heap, tokens[i], &node);

        if (rc != NTASI_AGX_HEAP_OK)
            return rc;
        if (node->state != required_state)
            return NTASI_AGX_HEAP_ERR_STATE;
        for (j = 0; j < i; j++) {
            if (token_equal(tokens[i], tokens[j]))
                return NTASI_AGX_HEAP_ERR_ARGUMENT;
        }
    }
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_validate_tokens(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count,
    enum ntasi_agx_heap_node_state required_state)
{
    if (required_state != NTASI_AGX_HEAP_NODE_RESERVED &&
        required_state != NTASI_AGX_HEAP_NODE_PUBLISHED &&
        required_state != NTASI_AGX_HEAP_NODE_QUARANTINED)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    return validate_token_set(heap, tokens, count, (uint8_t)required_state);
}

int ntasi_agx_heap_publish_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = validate_token_set(heap, tokens, count,
                                NTASI_AGX_HEAP_NODE_RESERVED);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++)
        heap->nodes[tokens[i].slot].state = NTASI_AGX_HEAP_NODE_PUBLISHED;
    if (count != 0)
        bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_abort_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = validate_token_set(heap, tokens, count,
                                NTASI_AGX_HEAP_NODE_RESERVED);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++) {
        struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        heap->allocated_bytes -= node->real_size;
        heap->active_count--;
        node_free(node);
    }
    if (count != 0)
        bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_discard_published_unobserved_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = validate_token_set(heap, tokens, count,
                                NTASI_AGX_HEAP_NODE_PUBLISHED);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++) {
        struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        heap->allocated_bytes -= node->real_size;
        heap->active_count--;
        node_free(node);
    }
    if (count != 0)
        bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

static bool checkpoint_top_is_valid(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint)
{
    uint64_t expected;
    uint64_t guard = 0;

    if (checkpoint->block_count == 0)
        return checkpoint->top == heap->config.base;
    expected = heap->blocks[checkpoint->block_count - 1u].dva;
    if (!add_u64(expected,
                 heap->blocks[checkpoint->block_count - 1u].size,
                 &expected))
        return false;
    if (heap->config.cpu_mapped) {
        guard = heap->config.page_size;
        if (guard < heap->config.min_alignment)
            guard = heap->config.min_alignment;
    }
    return add_u64(expected, guard, &expected) &&
           expected == checkpoint->top;
}

int ntasi_agx_heap_validate_rollback(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc;

    if (heap == NULL || checkpoint == NULL || checkpoint->reserved != 0 ||
        checkpoint->block_count > heap->block_count ||
        checkpoint->top < heap->config.base || checkpoint->top > heap->top ||
        checkpoint->reservation_sequence == 0 ||
        checkpoint->reservation_sequence > heap->next_reservation_sequence ||
        checkpoint->lifecycle_epoch != heap->lifecycle_epoch ||
        !checkpoint_top_is_valid(heap, checkpoint))
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    rc = validate_token_set(heap, tokens, count, NTASI_AGX_HEAP_NODE_RESERVED);
    if (rc != NTASI_AGX_HEAP_OK)
        return rc;

    for (i = 0; i < count; i++) {
        const struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        if (node->reservation_sequence < checkpoint->reservation_sequence)
            return NTASI_AGX_HEAP_ERR_STATE;
    }
    for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
        const struct ntasi_agx_heap_node *node = &heap->nodes[i];
        bool found = false;
        uint32_t j;

        if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
            node->reservation_sequence < checkpoint->reservation_sequence)
            continue;
        if (node->state != NTASI_AGX_HEAP_NODE_RESERVED)
            return NTASI_AGX_HEAP_ERR_STATE;
        for (j = 0; j < count; j++) {
            if (tokens[j].slot == i &&
                tokens[j].generation == node->generation) {
                found = true;
                break;
            }
        }
        if (!found)
            return NTASI_AGX_HEAP_ERR_STATE;
    }
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_rollback_to_checkpoint(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = ntasi_agx_heap_validate_rollback(heap, checkpoint, tokens, count);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++) {
        struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        heap->allocated_bytes -= node->real_size;
        heap->active_count--;
        node_free(node);
    }
    memset(&heap->blocks[checkpoint->block_count], 0,
           (heap->block_count - checkpoint->block_count) *
               sizeof(heap->blocks[0]));
    heap->block_count = checkpoint->block_count;
    heap->top = checkpoint->top;
    heap->next_reservation_sequence = checkpoint->reservation_sequence;
    bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

static void renumber_quarantine(struct ntasi_agx_heap *heap)
{
    uint64_t new_sequence = 1;

    while (new_sequence <= heap->quarantine_count) {
        uint64_t oldest = UINT64_MAX;
        uint32_t oldest_slot = NTASI_AGX_HEAP_MAX_NODES;
        uint32_t i;

        for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
            const struct ntasi_agx_heap_node *node = &heap->nodes[i];

            if (node->state == NTASI_AGX_HEAP_NODE_QUARANTINED &&
                node->quarantine_sequence >= new_sequence &&
                node->quarantine_sequence < oldest) {
                oldest = node->quarantine_sequence;
                oldest_slot = i;
            }
        }
        if (oldest_slot == NTASI_AGX_HEAP_MAX_NODES)
            break;
        heap->nodes[oldest_slot].quarantine_sequence = new_sequence++;
    }
    heap->next_quarantine_sequence = new_sequence;
}

int ntasi_agx_heap_retire(struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token)
{
    struct ntasi_agx_heap_node *node;
    int rc;

    if (heap == NULL)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    rc = node_for_token(heap, token, NULL);
    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    node = &heap->nodes[token.slot];
    if (node->state != NTASI_AGX_HEAP_NODE_PUBLISHED)
        return NTASI_AGX_HEAP_ERR_STATE;

    heap->active_count--;
    if (heap->config.keep_garbage) {
        if (heap->next_quarantine_sequence == UINT64_MAX)
            renumber_quarantine(heap);
        node->state = NTASI_AGX_HEAP_NODE_QUARANTINED;
        node->quarantine_sequence = heap->next_quarantine_sequence++;
        heap->quarantine_count++;
        heap->quarantined_bytes += node->real_size;
    } else {
        heap->allocated_bytes -= node->real_size;
        node_free(node);
    }
    bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

uint32_t ntasi_agx_heap_collect_garbage(struct ntasi_agx_heap *heap,
                                        uint32_t count)
{
    uint32_t collected = 0;

    if (heap == NULL)
        return 0;
    while (collected < count && heap->quarantine_count != 0) {
        uint64_t oldest = UINT64_MAX;
        uint32_t oldest_slot = NTASI_AGX_HEAP_MAX_NODES;
        uint32_t i;

        for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
            const struct ntasi_agx_heap_node *node = &heap->nodes[i];
            if (node->state == NTASI_AGX_HEAP_NODE_QUARANTINED &&
                node->quarantine_sequence < oldest) {
                oldest = node->quarantine_sequence;
                oldest_slot = i;
            }
        }
        if (oldest_slot == NTASI_AGX_HEAP_MAX_NODES)
            break;
        heap->allocated_bytes -= heap->nodes[oldest_slot].real_size;
        heap->quarantined_bytes -= heap->nodes[oldest_slot].real_size;
        heap->quarantine_count--;
        node_free(&heap->nodes[oldest_slot]);
        collected++;
    }
    if (collected != 0)
        bump_lifecycle_epoch(heap);
    return collected;
}

int ntasi_agx_heap_lookup(const struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token,
                          struct ntasi_agx_heap_allocation *out,
                          enum ntasi_agx_heap_node_state *state_out)
{
    const struct ntasi_agx_heap_node *node;
    int rc = node_for_token(heap, token, &node);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->token = token;
        out->dva = node->dva;
        out->size = node->size;
        out->real_size = node->real_size;
        out->block = node->block;
    }
    if (state_out != NULL)
        *state_out = (enum ntasi_agx_heap_node_state)node->state;
    return NTASI_AGX_HEAP_OK;
}
