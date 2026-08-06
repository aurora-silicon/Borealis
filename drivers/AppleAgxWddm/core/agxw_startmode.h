/* SPDX-License-Identifier: MIT */
#ifndef AGXW_STARTMODE_H
#define AGXW_STARTMODE_H

/*
 * Start-mode policy and the caps-probe telemetry record.
 *
 * WHY A CAPS-PROBE MODE EXISTS
 * ----------------------------
 * The largest open risk in this driver is not a GPU question at all -- it is
 * whether dxgkrnl on Windows 11 ARM64 accepts a WDDM 2.0 GpuMmu adapter whose
 * page-table geometry implies a 16 KiB page (CONTRACT.md SS4.6, SS11 items 1-2).
 * That question gates task #11's whole userspace-addressing model, and if the
 * answer is no, the architecture changes.
 *
 * It is answerable WITHOUT the GPU working, because it is decided entirely by
 * DxgkDdiQueryAdapterInfo during adapter start: dxgkrnl either accepts the
 * reported DXGK_DRIVERCAPS / DXGK_GPUMMUCAPS / DXGK_PAGE_TABLE_LEVEL_DESC and
 * starts the adapter, or it does not. No MMIO, no firmware, no initdata, no
 * AppleAgxGpu. So it is also independent of the currently-broken GPU initdata
 * boot chain.
 *
 * Caps-probe mode is therefore a deliberately inert adapter: it starts, answers
 * capability queries, records what dxgkrnl asked for, and REFUSES everything
 * else. It maps no MMIO, connects no interrupt, queues no DPC and touches no
 * hardware -- which also makes it safe to run alongside the ongoing
 * CLOCK_WATCHDOG_TIMEOUT investigation, since it cannot contribute load.
 *
 * IT IS OFF BY DEFAULT AND MUST STAY THAT WAY. The default is fail-closed: an
 * adapter that starts but cannot render is still an adapter the OS can try to
 * use, so it is opt-in per boot, matching this repo's existing discipline for
 * guarded bring-up switches.
 *
 * DEPENDENCIES: <stdint.h> only. Host-testable.
 */

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Registry value under the device's driver key selecting the start mode.
 * REG_DWORD. Absent or unreadable means AGXW_START_MODE_DISABLED. */
#define AGXW_START_MODE_VALUE_NAME L"AgxwStartMode"

enum agxw_start_mode {
    /* Default. StartDevice fails closed: no adapter is published. */
    AGXW_START_MODE_DISABLED = 0,
    /* Inert adapter. Answers capability queries and nothing else. */
    AGXW_START_MODE_CAPS_PROBE = 1,
    /* The real hardware lift. Not implemented yet; treated as DISABLED until
     * it is, so a stale registry value cannot half-start a driver. */
    AGXW_START_MODE_FULL = 2,
    AGXW_START_MODE_COUNT
};

/*
 * What a given mode permits. Everything defaults to forbidden; a mode must
 * positively enable a capability. This is the inverse of the usual "allow
 * unless denied" and it is deliberate: a new DDI added later is refused by
 * default rather than silently permitted in probe mode.
 */
struct agxw_start_policy {
    uint8_t publish_adapter;      /* StartDevice may return success */
    uint8_t answer_capability_queries; /* DxgkDdiQueryAdapterInfo */
    uint8_t touch_hardware;       /* map MMIO, power up, boot firmware */
    uint8_t connect_interrupt;    /* claim the ISR/DPC */
    uint8_t create_devices;       /* DxgkDdiCreateDevice */
    uint8_t create_allocations;   /* DxgkDdiCreateAllocation */
    uint8_t submit_work;          /* contexts, paging, submission */
    uint8_t answer_escapes;       /* DxgkDdiEscape */
};

/* Resolve a raw registry DWORD into a mode. Unknown or out-of-range values
 * resolve to DISABLED rather than to a default-on mode. */
enum agxw_start_mode agxw_start_mode_from_registry(uint32_t raw_value,
                                                   int value_present);

/* Fill the policy for a mode. Returns 0 on success, -1 for a NULL out-param or
 * an unknown mode (with the policy still zeroed, i.e. everything forbidden). */
int agxw_start_policy_for_mode(enum agxw_start_mode mode,
                               struct agxw_start_policy *out_policy);

/* -------------------------------------------------------------------------
 * Caps-probe telemetry.
 *
 * Written back to the device's driver key as a REG_BINARY so a boot can be read
 * back over SSH without a debugger attached. The whole point is to answer, from
 * a single boot: DID dxgkrnl engage the GpuMmu path, and did it accept our
 * 16 KiB page geometry?
 * ------------------------------------------------------------------------- */

#define AGXW_PROBE_VALUE_NAME L"AgxwCapsProbeResult"
#define AGXW_PROBE_MAGIC 0x50584741u /* 'AGXP', little-endian */
#define AGXW_PROBE_VERSION 1u

/* Which DxgkDdiQueryAdapterInfo types dxgkrnl asked for. Bit positions are our
 * own dense numbering, NOT the DXGK_QUERYADAPTERINFOTYPE values, so the record
 * stays stable if the WDK renumbers. */
enum agxw_probe_qai_bit {
    AGXW_PROBE_QAI_UMDRIVERPRIVATE = 0,
    AGXW_PROBE_QAI_DRIVERCAPS = 1,
    AGXW_PROBE_QAI_QUERYSEGMENT3 = 2,
    AGXW_PROBE_QAI_GPUMMUCAPS = 3,
    AGXW_PROBE_QAI_PAGETABLELEVELDESC = 4,
    AGXW_PROBE_QAI_ADAPTERTYPE = 5,
    AGXW_PROBE_QAI_OTHER = 6,
    AGXW_PROBE_QAI_BIT_COUNT
};

struct agxw_probe_result {
    uint32_t magic;        /* AGXW_PROBE_MAGIC */
    uint32_t version;      /* AGXW_PROBE_VERSION */
    uint32_t struct_size;
    uint32_t start_mode;   /* enum agxw_start_mode actually used */

    /* Bitmask of enum agxw_probe_qai_bit. THE headline datum: if
     * GPUMMUCAPS and PAGETABLELEVELDESC are both set, VidMm engaged the GpuMmu
     * path and our geometry was at least worth asking about. If DRIVERCAPS is
     * set but those two are not, VidMm declined GpuMmu -- which is the
     * falsifier for CONTRACT.md SS11 item 1. */
    uint32_t qai_types_requested;

    /* Bit N set means dxgkrnl asked for page-table level N. We report three
     * levels, so 0b111 is the expected value. */
    uint32_t pagetable_levels_requested;

    /* Count of QueryAdapterInfo calls whose OutputDataSize was smaller than the
     * struct we were asked to fill -- i.e. a WDK/OS struct-version mismatch.
     * Non-zero means our pinned WDK disagrees with the running OS. */
    uint32_t undersized_output_buffers;

    /* Count of QueryAdapterInfo types we refused with STATUS_NOT_SUPPORTED. */
    uint32_t unsupported_queries;

    /* Non-zero once StartDevice has returned success. */
    uint32_t start_completed;

    /* What we reported, echoed back so the record is self-describing and a
     * mismatch between intent and reality is visible without the source. */
    uint32_t reported_va_bits;
    uint32_t reported_pt_levels;
    uint32_t reported_page_size;
    uint32_t reported_wddm_version;
    uint32_t reported_segment_count;
    uint32_t reserved;
};

/* Record one QueryAdapterInfo call. Total and safe on any input. */
void agxw_probe_note_query(struct agxw_probe_result *result,
                           enum agxw_probe_qai_bit which);

/* Record that page-table level `level` was requested. Levels >= 32 are ignored
 * rather than shifting out of range. */
void agxw_probe_note_pagetable_level(struct agxw_probe_result *result,
                                     uint32_t level);

/* Initialise a record with the values this driver reports. */
void agxw_probe_init(struct agxw_probe_result *result,
                     enum agxw_start_mode mode);

/*
 * Did this boot establish that dxgkrnl engaged the GpuMmu path? Returns 1 for
 * yes, 0 for no, -1 if the record is unusable. This is the single question the
 * probe exists to answer, expressed once so the analysis cannot drift from the
 * data.
 */
int agxw_probe_gpummu_engaged(const struct agxw_probe_result *result);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_STARTMODE_H */
