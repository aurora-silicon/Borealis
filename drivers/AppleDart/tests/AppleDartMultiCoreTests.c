/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleDartMultiCore.h"

#include <stdio.h>
#include <stdlib.h>

/*
 * Exercises the multi-L1-window mapper that the cold-booted AOP needs: an AFK
 * dynamic window at L1 index 1 (DVA base 0x0200_0000) AND a fixed nub mapping
 * at the exact DVA the firmware faulted on, 0x9E24_0000 (L1 index 79) -- two
 * different L1 windows in one domain, which ntasi_dart_runtime cannot express.
 */

static uint64_t l1[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint64_t l2_afk[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint64_t l2_nub[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));
static uint64_t l2_spare[NTASI_DART_TABLE_ENTRIES]
    __attribute__((aligned(NTASI_DART_PAGE_SIZE)));

#define AFK_DVA_BASE   0x02000000ull      /* L1 index 1  */
#define AFK_L1_INDEX   1u
#define NUB_DVA        0x9E240000ull      /* the measured fault DVA */
#define NUB_L1_INDEX   79u
#define NUB_PHYS       0x2A6CC0000ull     /* 16-KiB aligned, < 1<<42 */

#define L1_OF(dva) ((uint32_t)((dva) >> 25))
#define L2_OF(dva) ((size_t)(((dva) >> 14) & 0x7ffu))

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-multi: FAIL: %s\n", what);
        exit(1);
    }
}

int main(void)
{
    struct ntasi_dart_multi multi;
    uint64_t physical = 0;
    uint64_t dva0 = 0, dva1 = 0;

    check(L1_OF(NUB_DVA) == NUB_L1_INDEX,
          "the fault DVA 0x9E240000 lands in L1 index 79");

    check(ntasi_dart_multi_init(&multi, l1, 0x100000000ull) ==
              NTASI_DART_RUNTIME_OK,
          "init adopts the L1 table");
    check(multi.l1 == l1 && multi.window_count == 0 && l1[NUB_L1_INDEX] == 0,
          "init leaves the L1 empty");
    check(ntasi_dart_multi_init(&multi, l1, 0x100000001ull) ==
              NTASI_DART_RUNTIME_ERR_ALIGN,
          "init rejects a misaligned L1 physical");
    check(ntasi_dart_multi_init(&multi, l1, 0x100000000ull) ==
              NTASI_DART_RUNTIME_OK,
          "re-init for the real run");

    /* Two windows in different L1 indices -- the whole point. */
    check(ntasi_dart_multi_add_window(&multi, AFK_L1_INDEX, l2_afk,
                                      0x100004000ull) == NTASI_DART_RUNTIME_OK,
          "register the AFK window at L1 index 1");
    check(ntasi_dart_multi_add_window(&multi, NUB_L1_INDEX, l2_nub,
                                      0x100008000ull) == NTASI_DART_RUNTIME_OK,
          "register the nub window at L1 index 79");
    check(multi.window_count == 2, "two windows recorded");
    check((l1[AFK_L1_INDEX] & NTASI_DART_PTE_VALID) != 0 &&
              (l1[NUB_L1_INDEX] & NTASI_DART_PTE_VALID) != 0,
          "both L1 entries are valid");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110, l1[NUB_L1_INDEX],
                                &physical) == NTASI_DART_OK &&
              physical == 0x100008000ull,
          "the nub L1 entry points at its L2");

    /* Duplicate index and aliasing are rejected. */
    check(ntasi_dart_multi_add_window(&multi, AFK_L1_INDEX, l2_spare,
                                      0x10000c000ull) ==
              NTASI_DART_RUNTIME_ERR_STATE,
          "a duplicate L1 index is rejected");
    check(ntasi_dart_multi_add_window(&multi, 5u, l2_afk, 0x10000c000ull) ==
              NTASI_DART_RUNTIME_ERR_ARGUMENT,
          "an L2 that aliases a registered table is rejected");
    check(ntasi_dart_multi_add_window(&multi, 5u, l2_spare,
                                      0x100008000ull) ==
              NTASI_DART_RUNTIME_ERR_ARGUMENT,
          "an L2 that physically aliases a registered table is rejected");

    /* Fixed map at the exact fault DVA, two pages. */
    check(ntasi_dart_multi_map_fixed(&multi, NUB_DVA, NUB_PHYS, 0x8000) ==
              NTASI_DART_RUNTIME_OK,
          "map the nub at its exact DVA");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                l2_nub[L2_OF(NUB_DVA)], &physical) ==
              NTASI_DART_OK && physical == NUB_PHYS,
          "nub page 0 translates to its physical");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                l2_nub[L2_OF(NUB_DVA) + 1], &physical) ==
              NTASI_DART_OK && physical == NUB_PHYS + 0x4000ull,
          "nub page 1 translates to its physical");

    /* Re-mapping the same DVA is rejected and leaves the mapping intact. */
    check(ntasi_dart_multi_map_fixed(&multi, NUB_DVA, NUB_PHYS, 0x4000) ==
              NTASI_DART_RUNTIME_ERR_STATE,
          "an occupied fixed leaf is rejected");

    /* A DVA whose L1 index has no window fails cleanly. */
    check(ntasi_dart_multi_map_fixed(&multi, 0x0A000000ull, NUB_PHYS,
                                     0x4000) == NTASI_DART_RUNTIME_ERR_RANGE,
          "a fixed map into an unregistered window is rejected");
    check(ntasi_dart_multi_map_fixed(&multi, NUB_DVA + 1u, NUB_PHYS,
                                     0x4000) == NTASI_DART_RUNTIME_ERR_ALIGN,
          "an unaligned fixed DVA is rejected");

    /* Atomicity: a two-page span crossing into an unregistered window writes
     * nothing -- neither the in-window first page nor the missing second. */
    check(ntasi_dart_multi_map_fixed(&multi, 0x9FFFC000ull, NUB_PHYS,
                                     0x8000) == NTASI_DART_RUNTIME_ERR_RANGE,
          "a span crossing an L1 boundary into no window is rejected");
    check(l2_nub[L2_OF(0x9FFFC000ull)] == 0,
          "the atomically-rejected span left its first leaf untouched");

    /* Dynamic allocation inside the AFK window. */
    check(ntasi_dart_multi_map_dynamic(&multi, AFK_L1_INDEX, 0x100100000ull,
                                       0x8000, &dva0) ==
              NTASI_DART_RUNTIME_OK,
          "dynamic map into the AFK window");
    check(dva0 == AFK_DVA_BASE, "first dynamic DVA is the window base");
    check(L1_OF(dva0) == AFK_L1_INDEX, "dynamic DVA stays in its window");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                l2_afk[1], &physical) == NTASI_DART_OK &&
              physical == 0x100104000ull,
          "dynamic second page physical");
    check(ntasi_dart_multi_map_dynamic(&multi, AFK_L1_INDEX, 0x100200000ull,
                                       0x4000, &dva1) ==
              NTASI_DART_RUNTIME_OK &&
              dva1 == AFK_DVA_BASE + 0x8000ull,
          "second dynamic allocation follows the first");
    check(ntasi_dart_multi_map_dynamic(&multi, 42u, 0x100200000ull, 0x4000,
                                       &dva1) == NTASI_DART_RUNTIME_ERR_RANGE,
          "dynamic map into an unregistered window is rejected");

    /* Unmap frees the leaves; a double unmap is rejected. */
    check(ntasi_dart_multi_unmap(&multi, NUB_DVA, 0x8000) ==
              NTASI_DART_RUNTIME_OK,
          "unmap the nub region");
    check(l2_nub[L2_OF(NUB_DVA)] == 0 && l2_nub[L2_OF(NUB_DVA) + 1] == 0,
          "nub leaves cleared");
    check(ntasi_dart_multi_unmap(&multi, NUB_DVA, 0x8000) ==
              NTASI_DART_RUNTIME_ERR_STATE,
          "a double unmap is rejected");
    check(ntasi_dart_multi_unmap(&multi, dva0, 0x8000) ==
              NTASI_DART_RUNTIME_OK,
          "unmap a dynamic allocation");

    /* The freed fixed DVA is remappable. */
    check(ntasi_dart_multi_map_fixed(&multi, NUB_DVA, NUB_PHYS, 0x4000) ==
              NTASI_DART_RUNTIME_OK,
          "the freed nub DVA is remappable");

    printf("apple-dart-multi: multi-L1 window mapping passed\n");
    return 0;
}
