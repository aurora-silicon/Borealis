/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleSartRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_WORDS 64u
#define LOG_CAPACITY 128u

struct write_record {
    uint32_t offset;
    uint32_t value;
};

struct fake_sart {
    uint32_t words[FAKE_WORDS];
    struct write_record log[LOG_CAPACITY];
    unsigned int log_count;
    unsigned int barriers;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-sart-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t fake_read32(void *opaque, uint32_t offset)
{
    struct fake_sart *fake = opaque;

    check((offset & 3u) == 0 && offset / 4u < FAKE_WORDS,
          "MMIO read in range");
    return fake->words[offset / 4u];
}

static void fake_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fake_sart *fake = opaque;

    check((offset & 3u) == 0 && offset / 4u < FAKE_WORDS,
          "MMIO write in range");
    fake->words[offset / 4u] = value;
    check(fake->log_count < LOG_CAPACITY, "write log capacity");
    fake->log[fake->log_count++] = (struct write_record){offset, value};
}

static void fake_barrier(void *opaque)
{
    ((struct fake_sart *)opaque)->barriers++;
}

static const struct ntasi_sart_runtime_ops g_ops = {
    .read32 = fake_read32,
    .write32 = fake_write32,
    .write_barrier = fake_barrier,
};

static void seed_entry(struct fake_sart *fake,
                       const struct ntasi_sart_params *params,
                       unsigned int entry, uint64_t paddr, uint64_t size)
{
    struct ntasi_sart_entry_regs regs;

    check(ntasi_sart_entry_encode(params, entry, params->flags_allow,
                                  paddr, size, &regs) == NTASI_SART_OK,
          "seed entry encodes");
    fake->words[regs.config.offset / 4u] = regs.config.value;
    fake->words[regs.paddr.offset / 4u] = regs.paddr.value;
    if (regs.num_writes == 3)
        fake->words[regs.size.offset / 4u] = regs.size.value;
}

static void exercise_generation(const struct ntasi_sart_params *params)
{
    struct ntasi_sart_runtime runtime;
    struct fake_sart fake;
    unsigned int entry = 99;
    unsigned int expected_writes = params->gen == NTASI_SART_GEN_V3 ? 3u : 2u;

    memset(&fake, 0, sizeof(fake));
    seed_entry(&fake, params, 0, UINT64_C(0x10000000), UINT64_C(0x2000));
    check(ntasi_sart_runtime_init(&runtime, params, &g_ops, &fake) == 0,
          "runtime initializes");
    check(runtime.protected_entries == 1,
          "firmware entry is protected");
    check(ntasi_sart_runtime_add(&runtime, UINT64_C(0x20000000),
                                 UINT64_C(0x4000), &entry) == 0,
          "region allocation succeeds");
    check(entry == 1 && runtime.used_entries == 2,
          "allocator skips protected entry");
    check(fake.log_count == expected_writes,
          "generation-specific programming write count");
    check(fake.log[0].offset == NTASI_SART_PADDR_OFFSET(1),
          "physical address is published first");
    check(fake.log[expected_writes - 1u].offset ==
              NTASI_SART_CONFIG_OFFSET(1),
          "permission flags are published last");
    check(ntasi_sart_runtime_remove(&runtime, UINT64_C(0x20000000),
                                    UINT64_C(0x4000)) == 0,
          "owned region removal succeeds");
    check(runtime.used_entries == 0 &&
              fake.words[NTASI_SART_CONFIG_OFFSET(1) / 4u] == 0,
          "removal revokes owned region");
    check(fake.words[NTASI_SART_CONFIG_OFFSET(0) / 4u] != 0,
          "protected firmware entry remains programmed");
    check(ntasi_sart_runtime_remove(&runtime, UINT64_C(0x10000000),
                                    UINT64_C(0x2000)) ==
              NTASI_SART_RUNTIME_ERR_NOT_FOUND,
          "protected region cannot be removed");
}

static void test_capacity_and_clear(void)
{
    struct ntasi_sart_runtime runtime;
    struct fake_sart fake;
    unsigned int entry;

    memset(&fake, 0, sizeof(fake));
    check(ntasi_sart_runtime_init(&runtime, &ntasi_sart_params_v3,
                                  &g_ops, &fake) == 0,
          "empty v3 runtime initializes");
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry)
        check(ntasi_sart_runtime_add(
                  &runtime, UINT64_C(0x10000000) +
                                    (uint64_t)entry * UINT64_C(0x1000),
                  UINT64_C(0x1000), NULL) == 0,
              "all SART entries allocate");
    check(ntasi_sart_runtime_add(&runtime, UINT64_C(0x30000000),
                                 UINT64_C(0x1000), NULL) ==
              NTASI_SART_RUNTIME_ERR_NO_SPACE,
          "full SART reports no space");
    ntasi_sart_runtime_clear_owned(&runtime);
    check(runtime.used_entries == 0, "clear drops owned bitmap");
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry)
        check(fake.words[NTASI_SART_CONFIG_OFFSET(entry) / 4u] == 0,
              "clear revokes every owned entry");
}

/*
 * The iBoot handoff case: entries this runtime never added must still be
 * closed, because SART is an ALLOW list and those windows sit over memory the
 * OS reclaims.  clear_owned() must NOT close them; close_all() must.
 */
static void test_close_all_revokes_inherited_entries(
    const struct ntasi_sart_params *params)
{
    struct ntasi_sart_runtime runtime;
    struct fake_sart fake;
    unsigned int still_armed = 123;
    unsigned int entry;
    uint8_t flags;
    uint64_t paddr;
    uint64_t size;

    /* Firmware (iBoot) arrives owning two entries; we add none. */
    memset(&fake, 0, sizeof(fake));
    seed_entry(&fake, params, 0, UINT64_C(0x2A2414000), UINT64_C(0x3000));
    seed_entry(&fake, params, 1, UINT64_C(0x2A2434000), UINT64_C(0x33000));
    check(ntasi_sart_runtime_init(&runtime, params, &g_ops, &fake) ==
              NTASI_SART_RUNTIME_OK,
          "init adopts the inherited entries");
    check(runtime.protected_entries != 0,
          "inherited entries are marked protected");
    check(runtime.used_entries == 0, "we own none of them");

    /* Read-back reports the true hardware state, not our bookkeeping. */
    check(ntasi_sart_runtime_read(&runtime, 0, &flags, &paddr, &size) ==
              NTASI_SART_RUNTIME_OK,
          "read decodes an inherited entry");
    check(paddr == UINT64_C(0x2A2414000) && size == UINT64_C(0x3000) &&
              flags != 0,
          "read returns the inherited address/size/flags");
    check(ntasi_sart_runtime_read(&runtime, NTASI_SART_MAX_ENTRIES, &flags,
                                  &paddr, &size) ==
              NTASI_SART_RUNTIME_ERR_ARGUMENT,
          "read rejects an out-of-range entry");

    /* clear_owned() must leave the inherited windows WIDE OPEN. */
    ntasi_sart_runtime_clear_owned(&runtime);
    check(fake.words[NTASI_SART_CONFIG_OFFSET(0) / 4u] != 0,
          "clear_owned leaves inherited entry 0 armed");
    check(fake.words[NTASI_SART_CONFIG_OFFSET(1) / 4u] != 0,
          "clear_owned leaves inherited entry 1 armed");

    /* close_all() must shut every one of them and prove it by read-back. */
    check(ntasi_sart_runtime_close_all(&runtime, &still_armed) ==
              NTASI_SART_RUNTIME_OK,
          "close_all reports the window shut");
    check(still_armed == 0, "close_all leaves nothing armed");
    for (entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry)
        check(fake.words[NTASI_SART_CONFIG_OFFSET(entry) / 4u] == 0,
              "close_all revoked every entry including inherited ones");
    check(runtime.protected_entries == 0 && runtime.used_entries == 0,
          "close_all drops both bitmaps");

    check(ntasi_sart_runtime_close_all(NULL, &still_armed) ==
              NTASI_SART_RUNTIME_ERR_ARGUMENT,
          "close_all rejects a NULL runtime");
    check(still_armed == 0, "close_all initialises the count on the error path");
}

int main(void)
{
    exercise_generation(&ntasi_sart_params_v0);
    exercise_generation(&ntasi_sart_params_v2);
    exercise_generation(&ntasi_sart_params_v3);
    test_capacity_and_clear();
    test_close_all_revokes_inherited_entries(&ntasi_sart_params_v0);
    test_close_all_revokes_inherited_entries(&ntasi_sart_params_v2);
    test_close_all_revokes_inherited_entries(&ntasi_sart_params_v3);
    puts("apple-sart-runtime: protected/owned v0/v2/v3 lifecycle passed");
    puts("apple-sart-runtime: close_all revokes inherited iBoot grants passed");
    return 0;
}
