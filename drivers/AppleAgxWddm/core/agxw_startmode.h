/* Copyright (c) 2026 Aurora Silicon */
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
    /* The real hardware lift. It resolves to a complete, hardware-permitting
     * policy, but StartDevice still preflights every backend callback and
     * fails before touching hardware while that backend is incomplete. */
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
#define AGXW_PROBE_VERSION 3u
#define AGXW_PROBE_QUERY_TRACE_COUNT 4u

/*
 * Persistent first FULL-start result.
 *
 * The binary record and its commit marker are separate registry values.  The
 * writer first stores/flushes a zero marker, then stores/flushes the binary,
 * and only then stores/flushes AGXW_FULL_START_COMMIT_VALUE.  A reader MUST
 * ignore the binary unless the marker has that exact value.  This prevents a
 * reset during ZwSetValueKey from turning a partial record into evidence.
 *
 * A committed record is never overwritten.  It therefore preserves the first
 * FULL attempt across later PnP retries, including a later disabled start that
 * would otherwise erase the only useful failure evidence.
 */
#define AGXW_FULL_START_FIRST_VALUE_NAME L"AgxwFullStartFirstResult"
#define AGXW_FULL_START_FIRST_VALID_VALUE_NAME \
    L"AgxwFullStartFirstResultValid"
/* The committed-once record above is exactly wrong for diagnosing a PnP
 * RESTART: by definition the first FULL start already committed, so every
 * later attempt is discarded and a failed disable/enable leaves no AGX
 * evidence at all -- measured as CM_PROB_FAILED_POST_START with a perfect
 * display start record and nothing whatsoever from the render half.  The
 * LATEST pair is always overwritten, so the two together answer both
 * questions: how did this adapter first come up, and what did the most recent
 * attempt do. */
#define AGXW_FULL_START_LATEST_VALUE_NAME L"AgxwFullStartLatestResult"
#define AGXW_FULL_START_LATEST_VALID_VALUE_NAME \
    L"AgxwFullStartLatestResultValid"
#define AGXW_FULL_START_ATTEMPTS_VALUE_NAME L"AgxwFullStartAttempts"
#define AGXW_FULL_START_MAGIC UINT32_C(0x46574741) /* 'AGWF', LE */
#define AGXW_FULL_START_VERSION 1u
#define AGXW_FULL_START_COMMIT_VALUE UINT32_C(0x56584741) /* 'AGXV', LE */
#define AGXW_FULL_START_STAGE_COUNT 9u
#define AGXW_FULL_START_NO_STAGE UINT32_MAX

struct agxw_full_start_result {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t start_mode;

    /* agxw_hardware_start() return (enum agxw_hardware_status). */
    int32_t orchestrator_status;
    /* The failing acquire/release stage, or AGXW_FULL_START_NO_STAGE. */
    uint32_t failed_stage;
    /* Stages still owned after rollback. A success has all nine bits set. */
    uint32_t acquired_mask;
    /* Exact current backend NTSTATUS, not its collapsed StartDevice status. */
    int32_t backend_status;
    /* Exact original acquire NTSTATUS if rollback later failed. */
    int32_t start_backend_status;
    /* NTSTATUS returned by DxgkDdiStartDevice. */
    int32_t returned_status;
    uint32_t stage_count;
    uint32_t reserved;
};

_Static_assert(sizeof(struct agxw_full_start_result) == 48u,
               "FULL-start telemetry ABI drift");

void agxw_full_start_result_capture(
    struct agxw_full_start_result *result,
    int32_t orchestrator_status,
    uint32_t failed_stage,
    uint32_t acquired_mask,
    int32_t backend_status,
    int32_t start_backend_status,
    int32_t returned_status);

/* Structural validation for both the kernel writer and offline decoders. */
int agxw_full_start_result_valid(
    const struct agxw_full_start_result *result);

/* Which DxgkDdiQueryAdapterInfo types dxgkrnl asked for. Bit positions are our
 * own dense numbering, NOT the DXGK_QUERYADAPTERINFOTYPE values, so the record
 * stays stable if the WDK renumbers. */
enum agxw_probe_qai_bit {
    AGXW_PROBE_QAI_UMDRIVERPRIVATE = 0,
    AGXW_PROBE_QAI_DRIVERCAPS = 1,
    AGXW_PROBE_QAI_QUERYSEGMENT4 = 2,
    AGXW_PROBE_QAI_GPUMMUCAPS = 3,
    AGXW_PROBE_QAI_PAGETABLELEVELDESC = 4,
    AGXW_PROBE_QAI_ADAPTERTYPE = 5,
    AGXW_PROBE_QAI_OTHER = 6,
    AGXW_PROBE_QAI_PHYSICALADAPTERCAPS = 7,
    AGXW_PROBE_QAI_64BITONLYCAPS = 8,
    AGXW_PROBE_QAI_NODEPERFDATA = 9,
    AGXW_PROBE_QAI_ADAPTERPERFDATA = 10,
    AGXW_PROBE_QAI_ADAPTERPERFDATA_CAPS = 11,
    AGXW_PROBE_QAI_GPUVERSION = 12,
    AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION = 13,
    AGXW_PROBE_QAI_BIT_COUNT
};

struct agxw_probe_query_trace {
    uint32_t raw_type;
    uint32_t input_size;
    uint32_t output_size;
    int32_t status;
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

    /* Raw WDK DXGK_QUERYADAPTERINFOTYPE values for the first two refused
     * queries. The dense qai_types_requested bitset intentionally cannot
     * answer which future/reserved numeric type dxgkrnl supplied. */
    uint32_t unsupported_query_type_count;
    uint32_t unsupported_query_type0;
    uint32_t unsupported_query_type1;
    uint32_t reserved;

    /* Exact first calls at the public DDI boundary. This distinguishes a
     * future-QAI refusal from a struct-size/version mismatch without needing
     * a kernel debugger. query_call_count is the total, not merely the number
     * retained in query_trace. */
    uint32_t query_call_count;
    struct agxw_probe_query_trace query_trace[AGXW_PROBE_QUERY_TRACE_COUNT];
};

/* Record one QueryAdapterInfo call. Total and safe on any input. */
void agxw_probe_note_query(struct agxw_probe_result *result,
                           enum agxw_probe_qai_bit which);

/* Record both the total and, for the first two calls, the exact raw WDK QAI
 * numeric type. Total and safe on any input. */
void agxw_probe_note_unsupported_query(struct agxw_probe_result *result,
                                       uint32_t raw_type);

void agxw_probe_note_query_call(struct agxw_probe_result *result,
                                uint32_t raw_type,
                                uint32_t input_size,
                                uint32_t output_size,
                                int32_t status);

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
