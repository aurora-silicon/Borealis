/* SPDX-License-Identifier: MIT */
#include "AppleSdHostDartCore.h"

#include <string.h>

static uint32_t sid_register(uint32_t base, uint32_t sid)
{
    return base + sid * 4u;
}

static uint32_t sid_group_register(uint32_t base, uint32_t sid)
{
    return base + (sid >> 5) * 4u;
}

static uint32_t sid_group_mask(uint32_t sid)
{
    return UINT32_C(1) << (sid & 31u);
}

static int read32(const struct ntasi_sd_dart_io *io, uint32_t offset,
                  uint32_t *value)
{
    return io->read32(io->context, offset, value) == 0
               ? NTASI_SD_DART_OK
               : NTASI_SD_DART_ERR_IO;
}

static int write32(const struct ntasi_sd_dart_io *io, uint32_t offset,
                   uint32_t value)
{
    return io->write32(io->context, offset, value) == 0
               ? NTASI_SD_DART_OK
               : NTASI_SD_DART_ERR_IO;
}

static int flush_sid(const struct ntasi_sd_dart_io *io, uint32_t sid,
                     uint32_t poll_attempts, uint32_t *poll_reads)
{
    uint32_t command;
    uint32_t poll;

    if (io->barrier(io->context) != 0)
        return NTASI_SD_DART_ERR_IO;
    if (write32(io, NTASI_SD_DART_TLB_COMMAND,
                NTASI_SD_DART_TLB_FLUSH_SID | sid) != NTASI_SD_DART_OK)
        return NTASI_SD_DART_ERR_IO;
    for (poll = 0; poll < poll_attempts; ++poll) {
        if (read32(io, NTASI_SD_DART_TLB_COMMAND, &command) !=
            NTASI_SD_DART_OK)
            return NTASI_SD_DART_ERR_IO;
        *poll_reads += 1u;
        if ((command & NTASI_SD_DART_TLB_BUSY) == 0u)
            return NTASI_SD_DART_OK;
    }
    return NTASI_SD_DART_ERR_TIMEOUT;
}

static int readback_blocked(const struct ntasi_sd_dart_io *io, uint32_t sid)
{
    uint32_t tcr;
    uint32_t ttbr;

    if (read32(io, sid_register(NTASI_SD_DART_TCR_BASE, sid), &tcr) !=
            NTASI_SD_DART_OK ||
        read32(io, sid_register(NTASI_SD_DART_TTBR_BASE, sid), &ttbr) !=
            NTASI_SD_DART_OK)
        return NTASI_SD_DART_ERR_IO;
    return tcr == 0u && ttbr == 0u ? NTASI_SD_DART_OK
                                   : NTASI_SD_DART_ERR_READBACK;
}

static int block_stream(const struct ntasi_sd_dart_io *io, uint32_t sid,
                        uint32_t poll_attempts, uint32_t *poll_reads)
{
    int clean = 1;

    if (write32(io, sid_group_register(NTASI_SD_DART_DISABLE_STREAMS, sid),
                sid_group_mask(sid)) != NTASI_SD_DART_OK)
        clean = 0;
    if (write32(io, sid_register(NTASI_SD_DART_TCR_BASE, sid), 0u) !=
        NTASI_SD_DART_OK)
        clean = 0;
    if (write32(io, sid_register(NTASI_SD_DART_TTBR_BASE, sid), 0u) !=
        NTASI_SD_DART_OK)
        clean = 0;
    if (flush_sid(io, sid, poll_attempts, poll_reads) != NTASI_SD_DART_OK)
        clean = 0;
    if (readback_blocked(io, sid) != NTASI_SD_DART_OK)
        clean = 0;
    return clean ? NTASI_SD_DART_OK : NTASI_SD_DART_ERR_ROLLBACK;
}

int ntasi_sd_dart_probe(struct ntasi_sd_dart_snapshot *snapshot,
                        const struct ntasi_sd_dart_io *io, uint32_t sid)
{
    uint32_t sid_count;
    uint32_t stream_mask;

    if (snapshot == NULL || io == NULL || io->read32 == NULL ||
        sid > NTASI_SD_DART_MAX_SID)
        return NTASI_SD_DART_ERR_ARGUMENT;
    memset(snapshot, 0, sizeof(*snapshot));
    if (read32(io, NTASI_SD_DART_PARAMS0, &snapshot->params0) != 0 ||
        read32(io, NTASI_SD_DART_PARAMS4, &snapshot->params4) != 0 ||
        read32(io, NTASI_SD_DART_PARAMS8, &snapshot->params8) != 0 ||
        read32(io, NTASI_SD_DART_PARAMSC, &snapshot->paramsc) != 0 ||
        read32(io, NTASI_SD_DART_PROTECT, &snapshot->protect) != 0 ||
        read32(io, sid_register(NTASI_SD_DART_TCR_BASE, sid),
               &snapshot->tcr) != 0 ||
        read32(io, sid_register(NTASI_SD_DART_TTBR_BASE, sid),
               &snapshot->ttbr) != 0 ||
        read32(io, NTASI_SD_DART_TLB_COMMAND,
               &snapshot->tlb_command) != 0 ||
        read32(io, sid_group_register(NTASI_SD_DART_ENABLE_STREAMS, sid),
               &snapshot->enabled_streams) != 0 ||
        read32(io, NTASI_SD_DART_ERROR, &snapshot->error) != 0 ||
        read32(io, NTASI_SD_DART_ERROR_STREAMS,
               &snapshot->error_streams) != 0)
        return NTASI_SD_DART_ERR_IO;

    snapshot->page_shift = (uint8_t)(
        (snapshot->params0 & NTASI_SD_DART_PARAMS0_PAGE_SHIFT_MASK) >>
        NTASI_SD_DART_PARAMS0_PAGE_SHIFT_SHIFT);
    snapshot->pa_width = (uint8_t)(
        (snapshot->params8 & NTASI_SD_DART_PARAMS8_PA_WIDTH_MASK) >>
        NTASI_SD_DART_PARAMS8_PA_WIDTH_SHIFT);
    sid_count = snapshot->paramsc & NTASI_SD_DART_PARAMSC_SID_COUNT_MASK;
    if (snapshot->page_shift != NTASI_SD_DART_PAGE_SHIFT ||
        snapshot->pa_width < NTASI_SD_DART_PAGE_SHIFT ||
        snapshot->pa_width > 63u || sid_count <= sid || sid_count > 256u)
        return NTASI_SD_DART_ERR_PARAMS;
    if ((snapshot->params4 & NTASI_SD_DART_PARAMS4_FULL_BYPASS) == 0u)
        return NTASI_SD_DART_ERR_UNSUPPORTED;
    if ((snapshot->protect & NTASI_SD_DART_PROTECT_TCR_TTBR) != 0u)
        return NTASI_SD_DART_ERR_PROTECTED;
    if ((snapshot->tlb_command & NTASI_SD_DART_TLB_BUSY) != 0u)
        return NTASI_SD_DART_ERR_BUSY;

    stream_mask = sid_group_mask(sid);
    snapshot->stream_enabled =
        (snapshot->enabled_streams & stream_mask) != 0u ? 1u : 0u;
    snapshot->preexisting_bypass =
        snapshot->tcr == NTASI_SD_DART_TCR_FULL_BYPASS &&
                snapshot->ttbr == 0u
            ? 1u
            : 0u;
    if ((snapshot->error & NTASI_SD_DART_ERROR_FLAG) != 0u ||
        snapshot->error_streams != 0u)
        return NTASI_SD_DART_ERR_FAULT;
    if ((snapshot->ttbr & NTASI_SD_DART_TTBR_VALID) != 0u ||
        (snapshot->tcr != 0u &&
         snapshot->tcr != NTASI_SD_DART_TCR_TRANSLATE &&
         snapshot->tcr != NTASI_SD_DART_TCR_FULL_BYPASS) ||
        (snapshot->stream_enabled != 0u &&
         snapshot->preexisting_bypass == 0u))
        return NTASI_SD_DART_ERR_LIVE;

    snapshot->sid_count = (uint16_t)sid_count;
    snapshot->sid = (uint8_t)sid;
    snapshot->valid = 1u;
    return NTASI_SD_DART_OK;
}

static int fail_after_write(struct ntasi_sd_dart_domain *domain,
                            const struct ntasi_sd_dart_io *io, uint32_t sid,
                            uint32_t poll_attempts, int failure_status)
{
    domain->failure_status = failure_status;
    domain->bypass_enabled = 0;
    domain->rollback_status = block_stream(io, sid, poll_attempts,
                                           &domain->poll_reads);
    return domain->rollback_status == NTASI_SD_DART_OK
               ? failure_status
               : NTASI_SD_DART_ERR_ROLLBACK;
}

int ntasi_sd_dart_enable_bypass(struct ntasi_sd_dart_domain *domain,
                                const struct ntasi_sd_dart_io *io,
                                int bus_master_clear, uint32_t sid,
                                uint32_t poll_attempts)
{
    uint32_t tcr;
    uint32_t ttbr;
    int status;

    if (domain == NULL || io == NULL || io->read32 == NULL ||
        io->write32 == NULL || io->barrier == NULL ||
        (bus_master_clear != 0 && bus_master_clear != 1) ||
        sid > NTASI_SD_DART_MAX_SID || poll_attempts == 0u ||
        poll_attempts > NTASI_SD_DART_MAX_POLLS)
        return NTASI_SD_DART_ERR_ARGUMENT;
    if (bus_master_clear == 0)
        return NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE;

    memset(domain, 0, sizeof(*domain));
    status = ntasi_sd_dart_probe(&domain->initial, io, sid);
    if (status != NTASI_SD_DART_OK) {
        domain->failure_status = status;
        return status;
    }

    domain->writes_started = 1;
    status = block_stream(io, sid, poll_attempts, &domain->poll_reads);
    if (status != NTASI_SD_DART_OK)
        return fail_after_write(domain, io, sid, poll_attempts, status);
    if (write32(io, sid_register(NTASI_SD_DART_TCR_BASE, sid),
                NTASI_SD_DART_TCR_FULL_BYPASS) != NTASI_SD_DART_OK)
        return fail_after_write(domain, io, sid, poll_attempts,
                                NTASI_SD_DART_ERR_IO);
    if (io->barrier(io->context) != 0)
        return fail_after_write(domain, io, sid, poll_attempts,
                                NTASI_SD_DART_ERR_IO);
    if (read32(io, sid_register(NTASI_SD_DART_TCR_BASE, sid), &tcr) != 0 ||
        read32(io, sid_register(NTASI_SD_DART_TTBR_BASE, sid), &ttbr) != 0 ||
        tcr != NTASI_SD_DART_TCR_FULL_BYPASS || ttbr != 0u)
        return fail_after_write(domain, io, sid, poll_attempts,
                                NTASI_SD_DART_ERR_READBACK);
    status = flush_sid(io, sid, poll_attempts, &domain->poll_reads);
    if (status != NTASI_SD_DART_OK)
        return fail_after_write(domain, io, sid, poll_attempts, status);
    if (write32(io, sid_group_register(NTASI_SD_DART_ENABLE_STREAMS, sid),
                sid_group_mask(sid)) != NTASI_SD_DART_OK)
        return fail_after_write(domain, io, sid, poll_attempts,
                                NTASI_SD_DART_ERR_IO);

    domain->failure_status = NTASI_SD_DART_OK;
    domain->rollback_status = NTASI_SD_DART_OK;
    domain->bypass_enabled = 1;
    return NTASI_SD_DART_OK;
}

int ntasi_sd_dart_disable(struct ntasi_sd_dart_domain *domain,
                          const struct ntasi_sd_dart_io *io,
                          int bus_master_clear, uint32_t sid,
                          uint32_t poll_attempts)
{
    int status;

    if (domain == NULL || io == NULL || io->read32 == NULL ||
        io->write32 == NULL || io->barrier == NULL ||
        (bus_master_clear != 0 && bus_master_clear != 1) ||
        sid > NTASI_SD_DART_MAX_SID || poll_attempts == 0u ||
        poll_attempts > NTASI_SD_DART_MAX_POLLS)
        return NTASI_SD_DART_ERR_ARGUMENT;
    if (bus_master_clear == 0)
        return NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE;

    status = block_stream(io, sid, poll_attempts, &domain->poll_reads);
    domain->bypass_enabled = 0;
    domain->rollback_status = status;
    return status;
}
