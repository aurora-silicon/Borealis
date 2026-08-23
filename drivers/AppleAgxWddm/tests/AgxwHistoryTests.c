/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_history.h"

struct fixture {
    uint32_t header[4];
    uint64_t private_data;
    uint64_t timestamps[4];
};

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "agxw-history: FAIL: %s\n", message);
        exit(1);
    }
}

static struct fixture make_fixture(void)
{
    struct fixture value = {
        {7u, 4u, 8u, 0u},
        UINT64_C(0xfeedfacecafebeef),
        {
            UINT64_C(1000000000),
            UINT64_C(2000000000),
            UINT64_C(3000000000),
            UINT64_C(4000000000),
        },
    };
    return value;
}

int main(void)
{
    struct fixture fixture = make_fixture();
    struct agxw_history_format_result result = {99u, 98u, 97u};
    uint64_t output[4] = {0u, 0u, 0u, 0u};

    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              (uint32_t)sizeof(output), 0u, &result) == AGXW_HISTORY_OK,
          "complete buffer formats");
    check(result.num_timestamps == 4u &&
              result.precision_bits == 64u && result.next_offset == 0u,
          "complete result reports count, precision and completion");
    check(memcmp(output, fixture.timestamps, sizeof(output)) == 0,
          "private bytes and header are excluded from output");

    memset(output, 0, sizeof(output));
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              2u * AGXW_HISTORY_TIMESTAMP_SIZE, 0u, &result) ==
              AGXW_HISTORY_OK,
          "partial first pass formats");
    check(result.num_timestamps == 2u && result.next_offset == 16u,
          "partial first pass publishes byte continuation");
    check(output[0] == fixture.timestamps[0] &&
              output[1] == fixture.timestamps[1],
          "partial first pass copies bounded prefix");

    memset(output, 0, sizeof(output));
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              (uint32_t)sizeof(output), result.next_offset, &result) ==
              AGXW_HISTORY_OK,
          "continuation formats");
    check(result.num_timestamps == 2u && result.next_offset == 0u &&
              output[0] == fixture.timestamps[2] &&
              output[1] == fixture.timestamps[3],
          "continuation resumes at the exact timestamp");

    fixture.header[3] = 1u;
    result.num_timestamps = 99u;
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              (uint32_t)sizeof(output), 0u, &result) ==
              AGXW_HISTORY_ERR_LAYOUT && result.num_timestamps == 99u,
          "reserved header bits fail without publishing output metadata");
    fixture = make_fixture();

    fixture.header[2] = 7u;
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              (uint32_t)sizeof(output), 0u, &result) ==
              AGXW_HISTORY_ERR_LAYOUT,
          "misaligned private data rejected");
    fixture = make_fixture();

    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture) - 1u, output,
              (uint32_t)sizeof(output), 0u, &result) ==
              AGXW_HISTORY_ERR_LAYOUT,
          "truncated source rejected");
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              (uint32_t)sizeof(output), 1u, &result) ==
              AGXW_HISTORY_ERR_LAYOUT,
          "unaligned continuation rejected");
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), output,
              (uint32_t)sizeof(output), 40u, &result) ==
              AGXW_HISTORY_ERR_LAYOUT,
          "past-end continuation rejected");
    check(agxw_history_format_64(
              &fixture, (uint32_t)sizeof(fixture), NULL, 0u,
              0u, &result) == AGXW_HISTORY_ERR_OUTPUT,
          "nonempty history requires progress-capable output");

    fixture.header[1] = 0u;
    check(agxw_history_format_64(
              &fixture, AGXW_HISTORY_HEADER_SIZE + 8u, NULL, 0u,
              0u, &result) == AGXW_HISTORY_OK &&
              result.num_timestamps == 0u && result.next_offset == 0u,
          "empty history completes without an output buffer");

    puts("agxw-history: PASS");
    return 0;
}
