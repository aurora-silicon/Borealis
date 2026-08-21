/* SPDX-License-Identifier: MIT */
#include "../AppleSdHostDartCore.h"

#include <stdio.h>
#include <string.h>

#define REG_WORDS (0x1800u / 4u)

struct fixture {
    uint32_t registers[REG_WORDS];
    uint32_t writes;
    uint32_t enable_writes;
    uint32_t disable_writes;
    uint32_t tlb_busy_reads;
    int tlb_command_written;
    int corrupt_tcr_readback;
};

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "AppleSdHostDartCore: FAIL: %s\n", message);
        ++failures;
    }
}

static int read32(void *context, uint32_t offset, uint32_t *value)
{
    struct fixture *fixture = context;

    if (value == NULL || (offset & 3u) != 0u || offset / 4u >= REG_WORDS)
        return -1;
    if (offset == NTASI_SD_DART_TLB_COMMAND && fixture->tlb_command_written &&
        fixture->tlb_busy_reads != 0u) {
        --fixture->tlb_busy_reads;
        *value = NTASI_SD_DART_TLB_BUSY;
        return 0;
    }
    *value = fixture->registers[offset / 4u];
    if (fixture->corrupt_tcr_readback &&
        offset == NTASI_SD_DART_TCR_BASE + 4u &&
        *value == NTASI_SD_DART_TCR_FULL_BYPASS)
        *value = NTASI_SD_DART_TCR_TRANSLATE;
    return 0;
}

static int write32(void *context, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = context;

    if ((offset & 3u) != 0u || offset / 4u >= REG_WORDS)
        return -1;
    ++fixture->writes;
    if (offset == NTASI_SD_DART_ENABLE_STREAMS)
        ++fixture->enable_writes;
    if (offset == NTASI_SD_DART_DISABLE_STREAMS)
        ++fixture->disable_writes;
    if (offset == NTASI_SD_DART_TLB_COMMAND)
        fixture->tlb_command_written = 1;
    fixture->registers[offset / 4u] = value;
    return 0;
}

static int barrier(void *context)
{
    (void)context;
    return 0;
}

static void init_fixture(struct fixture *fixture,
                         struct ntasi_sd_dart_io *io)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->registers[NTASI_SD_DART_PARAMS0 / 4u] =
        NTASI_SD_DART_PAGE_SHIFT <<
        NTASI_SD_DART_PARAMS0_PAGE_SHIFT_SHIFT;
    fixture->registers[NTASI_SD_DART_PARAMS4 / 4u] =
        NTASI_SD_DART_PARAMS4_FULL_BYPASS;
    fixture->registers[NTASI_SD_DART_PARAMS8 / 4u] =
        42u << NTASI_SD_DART_PARAMS8_PA_WIDTH_SHIFT;
    fixture->registers[NTASI_SD_DART_PARAMSC / 4u] = 256u;
    io->context = fixture;
    io->read32 = read32;
    io->write32 = write32;
    io->barrier = barrier;
}

static void test_read_only_probe(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snapshot;

    init_fixture(&fixture, &io);
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) == NTASI_SD_DART_OK,
          "valid T8110 probe succeeds");
    check(snapshot.valid && snapshot.sid_count == 256u &&
              snapshot.page_shift == 14u && snapshot.pa_width == 42u,
          "probe decodes the measured geometry");
    check(fixture.writes == 0u, "probe performs no writes");

    fixture.registers[NTASI_SD_DART_PARAMS4 / 4u] = 0u;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_UNSUPPORTED,
          "full bypass support is mandatory");
    check(fixture.writes == 0u, "unsupported probe remains read-only");
}

static void test_probe_rejects_live_or_faulted_state(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snapshot;

    init_fixture(&fixture, &io);
    fixture.registers[(NTASI_SD_DART_TTBR_BASE + 4u) / 4u] =
        NTASI_SD_DART_TTBR_VALID;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_LIVE,
          "valid inherited translation root is rejected");

    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_ENABLE_STREAMS / 4u] = 1u << 1;
    fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] =
        NTASI_SD_DART_TCR_TRANSLATE;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_LIVE,
          "enabled translating stream is rejected");

    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_ERROR / 4u] =
        NTASI_SD_DART_ERROR_FLAG;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) ==
              NTASI_SD_DART_ERR_FAULT,
          "latched DART fault is rejected");
    check(fixture.writes == 0u, "unsafe probes perform no writes");
}

static void test_probe_accepts_existing_full_bypass(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_snapshot snapshot;

    init_fixture(&fixture, &io);
    fixture.registers[NTASI_SD_DART_ENABLE_STREAMS / 4u] = 1u << 1;
    fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] =
        NTASI_SD_DART_TCR_FULL_BYPASS;
    check(ntasi_sd_dart_probe(&snapshot, &io, 1u) == NTASI_SD_DART_OK &&
              snapshot.preexisting_bypass == 1u &&
              snapshot.stream_enabled == 1u,
          "dedicated stream's existing full-bypass state is adoptable");
}

static void test_enable_and_disable(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_domain domain;

    init_fixture(&fixture, &io);
    fixture.tlb_busy_reads = 2u;
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_OK,
          "bypass transition succeeds");
    check(domain.bypass_enabled == 1 && fixture.enable_writes == 1u &&
              fixture.disable_writes == 1u,
          "stream is enabled only after one fail-closed transition");
    check(fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] ==
              NTASI_SD_DART_TCR_FULL_BYPASS &&
              fixture.registers[(NTASI_SD_DART_TTBR_BASE + 4u) / 4u] == 0u,
          "bypass has no translation root");
    check(ntasi_sd_dart_disable(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_OK,
          "teardown blocks the stream");
    check(domain.bypass_enabled == 0 &&
              fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] == 0u,
          "teardown leaves TCR blocked");
}

static void test_fail_closed_gates(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_domain domain;

    init_fixture(&fixture, &io);
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 0, 1u, 32u) ==
              NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE,
          "active PCI bus mastering rejects the transition");
    check(fixture.writes == 0u, "bus-master rejection performs no writes");

    fixture.registers[NTASI_SD_DART_PROTECT / 4u] =
        NTASI_SD_DART_PROTECT_TCR_TTBR;
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_ERR_PROTECTED,
          "protected TCR/TTBR reject the transition");
    check(fixture.writes == 0u, "protected rejection performs no writes");
}

static void test_readback_failure_rolls_back(void)
{
    struct fixture fixture;
    struct ntasi_sd_dart_io io;
    struct ntasi_sd_dart_domain domain;

    init_fixture(&fixture, &io);
    fixture.corrupt_tcr_readback = 1;
    check(ntasi_sd_dart_enable_bypass(&domain, &io, 1, 1u, 32u) ==
              NTASI_SD_DART_ERR_READBACK,
          "bad bypass readback returns the originating error");
    check(domain.rollback_status == NTASI_SD_DART_OK &&
              domain.bypass_enabled == 0,
          "bad readback rolls back successfully");
    check(fixture.registers[(NTASI_SD_DART_TCR_BASE + 4u) / 4u] == 0u &&
              fixture.registers[(NTASI_SD_DART_TTBR_BASE + 4u) / 4u] == 0u &&
              fixture.enable_writes == 0u,
          "rollback proves a blocked, never-enabled stream");
}

int main(void)
{
    test_read_only_probe();
    test_probe_rejects_live_or_faulted_state();
    test_probe_accepts_existing_full_bypass();
    test_enable_and_disable();
    test_fail_closed_gates();
    test_readback_failure_rolls_back();
    if (failures != 0)
        return 1;
    puts("AppleSdHostDartCore: PASS");
    return 0;
}
