/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHOST_DART_CORE_H
#define NTASI_APPLE_SDHOST_DART_CORE_H

#include <stdint.h>

#define NTASI_SD_DART_PARAMS0             0x0000u
#define NTASI_SD_DART_PARAMS4             0x0004u
#define NTASI_SD_DART_PARAMS8             0x0008u
#define NTASI_SD_DART_PARAMSC             0x000cu
#define NTASI_SD_DART_TLB_COMMAND         0x0080u
#define NTASI_SD_DART_ERROR               0x0100u
#define NTASI_SD_DART_ERROR_STREAMS       0x01c0u
#define NTASI_SD_DART_PROTECT             0x0200u
#define NTASI_SD_DART_ENABLE_STREAMS      0x0c00u
#define NTASI_SD_DART_DISABLE_STREAMS     0x0c20u
#define NTASI_SD_DART_TCR_BASE            0x1000u
#define NTASI_SD_DART_TTBR_BASE           0x1400u

#define NTASI_SD_DART_PARAMS0_PAGE_SHIFT_MASK 0x0f000000u
#define NTASI_SD_DART_PARAMS0_PAGE_SHIFT_SHIFT 24u
#define NTASI_SD_DART_PARAMS4_FULL_BYPASS 0x00000001u
#define NTASI_SD_DART_PARAMS8_PA_WIDTH_MASK 0x3f000000u
#define NTASI_SD_DART_PARAMS8_PA_WIDTH_SHIFT 24u
#define NTASI_SD_DART_PARAMSC_SID_COUNT_MASK 0x000001ffu
#define NTASI_SD_DART_PROTECT_TCR_TTBR    0x00000001u

#define NTASI_SD_DART_TLB_BUSY            0x80000000u
#define NTASI_SD_DART_ERROR_FLAG          0x80000000u
#define NTASI_SD_DART_TLB_FLUSH_SID       0x00000100u
#define NTASI_SD_DART_TCR_TRANSLATE       0x00000001u
#define NTASI_SD_DART_TCR_BYPASS_DART     0x00000002u
#define NTASI_SD_DART_TCR_BYPASS_DAPF     0x00000004u
#define NTASI_SD_DART_TCR_FULL_BYPASS     \
    (NTASI_SD_DART_TCR_BYPASS_DART | NTASI_SD_DART_TCR_BYPASS_DAPF)
#define NTASI_SD_DART_TTBR_VALID          0x00000001u
#define NTASI_SD_DART_PAGE_SHIFT          14u
#define NTASI_SD_DART_MAX_SID             255u
#define NTASI_SD_DART_MAX_POLLS           4096u

enum ntasi_sd_dart_status {
    NTASI_SD_DART_OK = 0,
    NTASI_SD_DART_ERR_ARGUMENT = -100,
    NTASI_SD_DART_ERR_IO = -101,
    NTASI_SD_DART_ERR_PARAMS = -102,
    NTASI_SD_DART_ERR_UNSUPPORTED = -103,
    NTASI_SD_DART_ERR_PROTECTED = -104,
    NTASI_SD_DART_ERR_BUSY = -105,
    NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE = -106,
    NTASI_SD_DART_ERR_READBACK = -107,
    NTASI_SD_DART_ERR_TIMEOUT = -108,
    NTASI_SD_DART_ERR_ROLLBACK = -109,
    NTASI_SD_DART_ERR_LIVE = -110,
    NTASI_SD_DART_ERR_FAULT = -111,
};

struct ntasi_sd_dart_io {
    void *context;
    int (*read32)(void *context, uint32_t offset, uint32_t *value);
    int (*write32)(void *context, uint32_t offset, uint32_t value);
    int (*barrier)(void *context);
};

struct ntasi_sd_dart_snapshot {
    uint32_t params0;
    uint32_t params4;
    uint32_t params8;
    uint32_t paramsc;
    uint32_t protect;
    uint32_t tcr;
    uint32_t ttbr;
    uint32_t tlb_command;
    uint32_t enabled_streams;
    uint32_t error;
    uint32_t error_streams;
    uint16_t sid_count;
    uint8_t sid;
    uint8_t page_shift;
    uint8_t pa_width;
    uint8_t valid;
    uint8_t stream_enabled;
    uint8_t preexisting_bypass;
};

struct ntasi_sd_dart_domain {
    struct ntasi_sd_dart_snapshot initial;
    uint32_t poll_reads;
    int failure_status;
    int rollback_status;
    int writes_started;
    int bypass_enabled;
};

/* Read and validate the T8110 block without changing hardware state. */
int ntasi_sd_dart_probe(struct ntasi_sd_dart_snapshot *snapshot,
                        const struct ntasi_sd_dart_io *io, uint32_t sid);

/*
 * Put one dedicated stream in full bypass. bus_master_clear must be exactly
 * one, derived while the caller owns the endpoint's PCI command register.
 * Any failure after the first write leaves the stream disabled with TCR and
 * TTBR cleared, or returns ERR_ROLLBACK if that fail-closed state cannot be
 * proved.
 */
int ntasi_sd_dart_enable_bypass(struct ntasi_sd_dart_domain *domain,
                                const struct ntasi_sd_dart_io *io,
                                int bus_master_clear, uint32_t sid,
                                uint32_t poll_attempts);

/* Disable the stream and prove TCR/TTBR are clear before endpoint teardown. */
int ntasi_sd_dart_disable(struct ntasi_sd_dart_domain *domain,
                          const struct ntasi_sd_dart_io *io,
                          int bus_master_clear, uint32_t sid,
                          uint32_t poll_attempts);

#endif
