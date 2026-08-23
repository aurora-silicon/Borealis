/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleDartInheritedLookupCore.h"

static int map_l2(
    const uint64_t root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    size_t root_index, const struct ntasi_dart_inherited_lookup_ops *ops,
    void *opaque, const uint64_t **table, uint64_t *table_physical)
{
    uint64_t entry;
    int status;

    if (root_index >= NTASI_DART_INHERITED_TABLE_ENTRIES) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
    }
    entry = root[root_index];
    if (!ntasi_dart_pte_is_valid(entry)) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND;
    }
    status = ntasi_dart_pte_decode(&ntasi_dart_params_t8110, entry,
                                    table_physical);
    if (status != NTASI_DART_OK || *table_physical == 0) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_WIRE;
    }
    *table = NULL;
    if (ops->map_table(opaque, *table_physical, table) != 0 ||
        *table == NULL ||
        ((uintptr_t)*table & (sizeof(uint64_t) - 1u)) != 0) {
        if (*table != NULL) {
            ops->unmap_table(opaque, *table, *table_physical);
            *table = NULL;
        }
        return NTASI_DART_INHERITED_LOOKUP_ERR_MAP;
    }
    return NTASI_DART_INHERITED_LOOKUP_OK;
}

static int run_matches(
    const uint64_t root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    size_t first_page, uint64_t target_physical, size_t page_count,
    const struct ntasi_dart_inherited_lookup_ops *ops, void *opaque)
{
    const uint64_t *table = NULL;
    uint64_t table_physical = 0;
    size_t mapped_root = SIZE_MAX;
    size_t page;
    int result = NTASI_DART_INHERITED_LOOKUP_OK;

    for (page = 0; page < page_count; page++) {
        size_t absolute = first_page + page;
        size_t root_index =
            absolute / NTASI_DART_INHERITED_TABLE_ENTRIES;
        size_t leaf_index =
            absolute % NTASI_DART_INHERITED_TABLE_ENTRIES;
        uint64_t expected;
        uint64_t physical;
        int status;

        if (root_index >= NTASI_DART_INHERITED_TABLE_ENTRIES ||
            page > (UINT64_MAX - target_physical) / NTASI_DART_PAGE_SIZE) {
            result = NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
            break;
        }
        if (root_index != mapped_root) {
            if (table != NULL) {
                ops->unmap_table(opaque, table, table_physical);
                table = NULL;
            }
            status = map_l2(root, root_index, ops, opaque, &table,
                            &table_physical);
            if (status != NTASI_DART_INHERITED_LOOKUP_OK) {
                result = status;
                break;
            }
            mapped_root = root_index;
        }
        expected = target_physical +
                   (uint64_t)page * NTASI_DART_PAGE_SIZE;
        status = ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                       table[leaf_index], &physical);
        if (status == NTASI_DART_ERR_INVALID || physical != expected) {
            result = NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND;
            break;
        }
        if (status != NTASI_DART_OK) {
            result = NTASI_DART_INHERITED_LOOKUP_ERR_WIRE;
            break;
        }
    }
    if (table != NULL) {
        ops->unmap_table(opaque, table, table_physical);
    }
    return result;
}

int ntasi_dart_inherited_find_mapping(
    const uint64_t root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    uint64_t vm_base, uint64_t target_physical, uint64_t length,
    const struct ntasi_dart_inherited_lookup_ops *ops, void *opaque,
    uint64_t *iova)
{
    uint64_t rounded_length;
    size_t page_count;
    size_t root_index;

    if (root == NULL || ops == NULL || ops->map_table == NULL ||
        ops->unmap_table == NULL || iova == NULL || length == 0) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_ARGUMENT;
    }
    if (((uintptr_t)root & (sizeof(uint64_t) - 1u)) != 0 ||
        (vm_base & (NTASI_DART_INHERITED_ROOT_SPAN - 1u)) != 0 ||
        (target_physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_ALIGN;
    }
    if (length > UINT64_MAX - (NTASI_DART_PAGE_SIZE - 1u)) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
    }
    rounded_length = (length + (NTASI_DART_PAGE_SIZE - 1u)) &
                     ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u);
    page_count = (size_t)(rounded_length / NTASI_DART_PAGE_SIZE);
    if (page_count == 0 ||
        page_count > (size_t)NTASI_DART_INHERITED_TABLE_ENTRIES *
                         NTASI_DART_INHERITED_TABLE_ENTRIES ||
        target_physical >
            UINT64_MAX - (rounded_length - NTASI_DART_PAGE_SIZE)) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
    }

    for (root_index = 0;
         root_index < NTASI_DART_INHERITED_TABLE_ENTRIES; root_index++) {
        const uint64_t *table;
        uint64_t table_physical;
        size_t leaf_index;
        int status;

        if (!ntasi_dart_pte_is_valid(root[root_index])) {
            continue;
        }
        status = map_l2(root, root_index, ops, opaque, &table,
                        &table_physical);
        if (status != NTASI_DART_INHERITED_LOOKUP_OK) {
            return status;
        }
        for (leaf_index = 0;
             leaf_index < NTASI_DART_INHERITED_TABLE_ENTRIES;
             leaf_index++) {
            uint64_t physical;
            size_t first_page;

            status = ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                           table[leaf_index], &physical);
            if (status == NTASI_DART_ERR_INVALID) {
                continue;
            }
            if (status != NTASI_DART_OK) {
                ops->unmap_table(opaque, table, table_physical);
                return NTASI_DART_INHERITED_LOOKUP_ERR_WIRE;
            }
            if (physical != target_physical) {
                continue;
            }
            first_page =
                root_index * NTASI_DART_INHERITED_TABLE_ENTRIES +
                leaf_index;
            ops->unmap_table(opaque, table, table_physical);
            status = run_matches(root, first_page, target_physical,
                                 page_count, ops, opaque);
            if (status == NTASI_DART_INHERITED_LOOKUP_OK) {
                uint64_t offset =
                    (uint64_t)first_page * NTASI_DART_PAGE_SIZE;

                if (vm_base > UINT64_MAX - offset) {
                    return NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
                }
                *iova = vm_base + offset;
                return NTASI_DART_INHERITED_LOOKUP_OK;
            }
            if (status != NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND) {
                return status;
            }
            /* Re-map this root table to continue searching for a later
             * occurrence of the same PA after an incomplete candidate. */
            status = map_l2(root, root_index, ops, opaque, &table,
                            &table_physical);
            if (status != NTASI_DART_INHERITED_LOOKUP_OK) {
                return status;
            }
        }
        ops->unmap_table(opaque, table, table_physical);
    }
    return NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND;
}

struct common_run_state {
    uint64_t minimum_pages;
    uint64_t start_page;
    uint64_t start_physical;
    uint64_t pages;
    uint64_t selected_page;
    uint64_t selected_physical;
    uint64_t selected_pages;
    unsigned candidates;
};

static int finish_common_run(struct common_run_state *state)
{
    if (state->pages >= state->minimum_pages) {
        state->candidates++;
        if (state->candidates == 1u) {
            state->selected_page = state->start_page;
            state->selected_physical = state->start_physical;
            state->selected_pages = state->pages;
        }
    }
    state->pages = 0;
    return state->candidates > 1u
               ? NTASI_DART_INHERITED_LOOKUP_ERR_AMBIGUOUS
               : NTASI_DART_INHERITED_LOOKUP_OK;
}

static int extend_common_run(struct common_run_state *state,
                             uint64_t absolute_page, uint64_t physical)
{
    uint64_t expected;

    if (state->pages != 0) {
        if (state->pages <=
                (UINT64_MAX - state->start_physical) /
                    NTASI_DART_PAGE_SIZE &&
            state->start_page <= UINT64_MAX - state->pages) {
            expected = state->start_physical +
                       state->pages * NTASI_DART_PAGE_SIZE;
            if (absolute_page == state->start_page + state->pages &&
                physical == expected) {
                state->pages++;
                return NTASI_DART_INHERITED_LOOKUP_OK;
            }
        }
        if (finish_common_run(state) != NTASI_DART_INHERITED_LOOKUP_OK) {
            return NTASI_DART_INHERITED_LOOKUP_ERR_AMBIGUOUS;
        }
    }
    state->start_page = absolute_page;
    state->start_physical = physical;
    state->pages = 1;
    return NTASI_DART_INHERITED_LOOKUP_OK;
}

int ntasi_dart_inherited_find_unique_common_run(
    const uint64_t first_root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    const struct ntasi_dart_inherited_lookup_ops *first_ops,
    void *first_opaque,
    const uint64_t second_root[NTASI_DART_INHERITED_TABLE_ENTRIES],
    const struct ntasi_dart_inherited_lookup_ops *second_ops,
    void *second_opaque, uint64_t vm_base, uint64_t minimum_length,
    uint64_t *iova, uint64_t *physical_address, uint64_t *mapped_length)
{
    struct common_run_state state = {0};
    uint64_t rounded_length;
    size_t root_index;

    if (first_root == NULL || second_root == NULL || first_ops == NULL ||
        second_ops == NULL || first_ops->map_table == NULL ||
        first_ops->unmap_table == NULL || second_ops->map_table == NULL ||
        second_ops->unmap_table == NULL || iova == NULL ||
        physical_address == NULL || mapped_length == NULL ||
        minimum_length == 0) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_ARGUMENT;
    }
    if (((uintptr_t)first_root & (sizeof(uint64_t) - 1u)) != 0 ||
        ((uintptr_t)second_root & (sizeof(uint64_t) - 1u)) != 0 ||
        (vm_base & (NTASI_DART_INHERITED_ROOT_SPAN - 1u)) != 0) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_ALIGN;
    }
    if (minimum_length > UINT64_MAX - (NTASI_DART_PAGE_SIZE - 1u)) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
    }
    rounded_length =
        (minimum_length + (NTASI_DART_PAGE_SIZE - 1u)) &
        ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u);
    state.minimum_pages = rounded_length / NTASI_DART_PAGE_SIZE;

    for (root_index = 0;
         root_index < NTASI_DART_INHERITED_TABLE_ENTRIES; root_index++) {
        const uint64_t *first_table = NULL;
        const uint64_t *second_table = NULL;
        uint64_t first_table_physical = 0;
        uint64_t second_table_physical = 0;
        size_t leaf_index;
        int first_status;
        int second_status;
        int status = NTASI_DART_INHERITED_LOOKUP_OK;

        if (!ntasi_dart_pte_is_valid(first_root[root_index]) ||
            !ntasi_dart_pte_is_valid(second_root[root_index])) {
            status = finish_common_run(&state);
            if (status != NTASI_DART_INHERITED_LOOKUP_OK) {
                return status;
            }
            continue;
        }
        first_status = map_l2(first_root, root_index, first_ops,
                              first_opaque, &first_table,
                              &first_table_physical);
        if (first_status != NTASI_DART_INHERITED_LOOKUP_OK) {
            return first_status;
        }
        second_status = map_l2(second_root, root_index, second_ops,
                               second_opaque, &second_table,
                               &second_table_physical);
        if (second_status != NTASI_DART_INHERITED_LOOKUP_OK) {
            first_ops->unmap_table(first_opaque, first_table,
                                   first_table_physical);
            return second_status;
        }
        for (leaf_index = 0;
             leaf_index < NTASI_DART_INHERITED_TABLE_ENTRIES;
             leaf_index++) {
            uint64_t first_physical;
            uint64_t second_physical;
            uint64_t absolute_page =
                (uint64_t)root_index *
                    NTASI_DART_INHERITED_TABLE_ENTRIES +
                (uint64_t)leaf_index;

            first_status = ntasi_dart_pte_decode(
                &ntasi_dart_params_t8110, first_table[leaf_index],
                &first_physical);
            second_status = ntasi_dart_pte_decode(
                &ntasi_dart_params_t8110, second_table[leaf_index],
                &second_physical);
            if (first_status == NTASI_DART_OK &&
                second_status == NTASI_DART_OK &&
                first_physical == second_physical) {
                status = extend_common_run(&state, absolute_page,
                                           first_physical);
            } else if ((first_status == NTASI_DART_OK ||
                        first_status == NTASI_DART_ERR_INVALID) &&
                       (second_status == NTASI_DART_OK ||
                        second_status == NTASI_DART_ERR_INVALID)) {
                status = finish_common_run(&state);
            } else {
                status = NTASI_DART_INHERITED_LOOKUP_ERR_WIRE;
            }
            if (status != NTASI_DART_INHERITED_LOOKUP_OK) {
                break;
            }
        }
        second_ops->unmap_table(second_opaque, second_table,
                                second_table_physical);
        first_ops->unmap_table(first_opaque, first_table,
                               first_table_physical);
        if (status != NTASI_DART_INHERITED_LOOKUP_OK) {
            return status;
        }
    }
    if (finish_common_run(&state) != NTASI_DART_INHERITED_LOOKUP_OK) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_AMBIGUOUS;
    }
    if (state.candidates == 0u) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND;
    }
    if (state.selected_page >
            (UINT64_MAX - vm_base) / NTASI_DART_PAGE_SIZE ||
        state.selected_pages > UINT64_MAX / NTASI_DART_PAGE_SIZE) {
        return NTASI_DART_INHERITED_LOOKUP_ERR_RANGE;
    }
    *iova = vm_base + state.selected_page * NTASI_DART_PAGE_SIZE;
    *physical_address = state.selected_physical;
    *mapped_length = state.selected_pages * NTASI_DART_PAGE_SIZE;
    return NTASI_DART_INHERITED_LOOKUP_OK;
}
