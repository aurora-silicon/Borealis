/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agx_submission_retirement.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void test_retryable_order(void)
{
    struct ntasi_agx_submission_retirement state;
    uint32_t index;

    memset(&state, 0xa5, sizeof(state));
    check(ntasi_agx_submission_retirement_init(
              9, 3, 2, (UINT64_C(1) << 2) | (UINT64_C(1) << 7),
              UINT64_C(1) << 7, true, &state) ==
              NTASI_AGX_SUBMISSION_RETIREMENT_OK,
          "initialize compact ownership");
    check(ntasi_agx_submission_retirement_next_vm(&state, &index) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              index == 1 &&
              ntasi_agx_submission_retirement_confirm_vm(&state, 0) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE &&
              state.vm_remaining == 2,
          "failed VM retire does not advance cursor");
    check(ntasi_agx_submission_retirement_confirm_vm(&state, 1) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              ntasi_agx_submission_retirement_next_vm(&state, &index) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              index == 0 &&
              ntasi_agx_submission_retirement_confirm_vm(&state, 0) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK,
          "VM cursor retires in reverse order");
    check(ntasi_agx_submission_retirement_next_global(&state, &index) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              index == 2 &&
              ntasi_agx_submission_retirement_confirm_global(&state, 2) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              ntasi_agx_submission_retirement_confirm_global(&state, 1) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              ntasi_agx_submission_retirement_confirm_global(&state, 0) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK,
          "global cursor retires in reverse order");
    check(ntasi_agx_submission_retirement_confirm_rebind(&state) ==
              NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE,
          "rebind cannot invalidate before scenes retire");
    check(ntasi_agx_submission_retirement_next_scene(&state, &index) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              index == 2 &&
              ntasi_agx_submission_retirement_confirm_scene(&state, 7) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_ERR_STATE &&
              ntasi_agx_submission_retirement_confirm_scene(&state, 2) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              ntasi_agx_submission_retirement_next_scene(&state, &index) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              index == 7 &&
              ntasi_agx_submission_retirement_confirm_scene(&state, 7) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK,
          "Scene cursor is deterministic and retryable");
    check(ntasi_agx_submission_retirement_confirm_rebind(&state) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              ntasi_agx_submission_retirement_confirm_tpc(&state) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              ntasi_agx_submission_retirement_ready(&state) &&
              ntasi_agx_submission_retirement_finish(&state) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_OK &&
              !state.initialized,
          "all owners drain before final release");
}

static void test_invalid_init_atomic(void)
{
    struct ntasi_agx_submission_retirement state;
    struct ntasi_agx_submission_retirement before;

    memset(&state, 0x5a, sizeof(state));
    before = state;
    check(ntasi_agx_submission_retirement_init(
              1, 1, 0, UINT64_C(1) << 4, UINT64_C(1) << 5, true,
              &state) == NTASI_AGX_SUBMISSION_RETIREMENT_ERR_ARGUMENT &&
              memcmp(&state, &before, sizeof(state)) == 0,
          "invalid rebind ownership leaves output unchanged");
    check(ntasi_agx_submission_retirement_init(
              1, 1, 0, 0, 0, true, &state) ==
                  NTASI_AGX_SUBMISSION_RETIREMENT_ERR_ARGUMENT &&
              memcmp(&state, &before, sizeof(state)) == 0,
          "TPC ownership must match render Scene ownership");
}

int main(void)
{
    test_retryable_order();
    test_invalid_init_atomic();
    printf("agx-submission-retirement: retryable compact ownership passed\n");
    return 0;
}
