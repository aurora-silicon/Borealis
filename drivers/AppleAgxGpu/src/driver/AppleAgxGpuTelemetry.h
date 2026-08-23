/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_GPU_TELEMETRY_H
#define APPLE_AGX_GPU_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleAgxGpu.
 *
 * WHY THIS EXISTS
 * ---------------
 * KMDF erases this driver's start failures. A non-success return from
 * EvtDeviceD0Entry fails the implicit D0 transition and
 * FxPkgPnp::PnpEventHardwareAvailablePowerPolicyFailed() reports the pending
 * START irp with the CONSTANT status STATUS_DEVICE_POWER_FAILURE
 * (0xC000009E). The same constant is stamped when
 * FxPkgPnp::PowerD0StartingConnectInterrupt() fails -- and that step runs
 * AFTER EvtDeviceD0Entry has already returned success. So Device Manager's
 * "code 10 / 0xC000009E" cannot distinguish:
 *
 *   (a) the driver's own D0Entry refused, and
 *   (b) the driver's D0Entry succeeded and KMDF could not connect the
 *       interrupt.
 *
 * On 2026-07-31 that ambiguity cost a full boot: a real defect was fixed in
 * the calibration-blob gate, the status did not move, and there was no way
 * to tell from the desktop whether the fix had taken effect. This record
 * closes that gap without a kernel debugger.
 *
 * WHERE IT IS WRITTEN
 * -------------------
 * Under PLUGPLAY_REGKEY_DRIVER -- the driver's own software key -- NOT
 * PLUGPLAY_REGKEY_DEVICE. drivers/AppleBcmWifi/AppleBcmWifiTelemetry.h
 * records the defect this avoids: AppleDisplay's equivalent wrote to the
 * device key, the open failed, the failure hit a bare `return;`, and the
 * telemetry silently never landed. Every failure path in the writer
 * (src/driver/telemetry.c AgxkmdPublishStartTelemetry) is logged via
 * DbgPrintEx instead of swallowed.
 *
 * A human at the desktop reads it with:
 *
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\
 *              {4d36e968-e325-11ce-bfc1-08002be10318}\<NNNN>" /v
 *              AppleAgxGpuStartTelemetryV1
 *
 * where <NNNN> is the AppleAgxGpu instance's driver key (Device Manager ->
 * Details -> "Driver key"). The value is REG_BINARY, little-endian, and the
 * offsets below are frozen by _Static_assert precisely so a hex dump can be
 * decoded by hand.
 *
 * OFFSETS ARE LOAD-BEARING
 * ------------------------
 * This project has been burned repeatedly by unverified struct offsets
 * (the source-level contract "Verify struct offsets, not headers"). Every field a
 * decoder reads is anchored with an explicit _Static_assert below, and the
 * total size is asserted too. Fields are ordered widest-first so natural
 * alignment inserts no implicit padding anywhere.
 *
 * READING A STAGE-10 FAILURE BY HAND (v2)
 * ---------------------------------------
 * All little-endian, byte offsets into the REG_BINARY value:
 *
 *    36  stage                 10 == APPLE_AGX_GPU_STAGE_POWER_UP
 *    44  terminal_status       C3 00 00 C0 == 0xC00000A3 DEVICE_NOT_READY
 *    76  power_up_status       ditto
 *   144  power_up_step         WHICH substep -- see enum apple_pmgr_gpu_up_step
 *   148  power_up_rc           -2 (fe ff ff ff) == BLOCKED, -3 == TIMEOUT
 *   152  pmgr_gpx              raw PS register, PMGR+0x000
 *   156  pmgr_afr              raw PS register, PMGR+0x100
 *   164  pmgr_gfx              raw PS register, PMGR+0x108
 *   184  handoff_flags         placeholder-vs-real calibration, measured
 *   188  preboot_handoff_present  firmware's own claim, or 0xffffffff
 *
 * READING THE LEGACY v3 BLOCK BY HAND
 * -----------------------------------
 *   224  start_guard_flags     retired; zero in current drivers
 *   228  start_guard_attempts  retired; zero in current drivers
 *   232  start_guard_unclean   retired; zero in current drivers
 *   240  stage_gate_present    1 when AgxMaxInitStage is set
 *   244  stage_gate_max_stage  the last stage the driver was allowed to run
 *   248  gate_stopped_stage    the stage the gate refused, or 0
 *   252  mailbox_interrupt_created  1 iff a WDFINTERRUPT exists for AIC 1146
 *
 * READING A FIRMWARE-BOOT STOP BY HAND (v4)
 * -----------------------------------------
 *   264  firmware_step         last COMPLETED sub-step of stage 12 --
 *                              see enum apple_agx_gpu_firmware_step
 *   268  firmware_step_gate_present  1 when AgxMaxFirmwareStep is set
 *   272  firmware_step_gate_max      the last sub-step allowed to run
 *   276  firmware_gate_stopped_step  the sub-step the gate refused, or 0
 *
 * If flags bit 16 (FIRMWARE_STEP_GATED) is set, firmware boot stopped because
 * of the registry knob, NOT because the hardware refused. `firmware_step` is
 * then exactly how far the sequence was permitted to get.
 *
 * READING A DEVICECONTROL BOOT TIMEOUT BY HAND (v5)
 * -------------------------------------------------
 *   280  devctrl_rptr          firmware's final DeviceControl read pointer
 *   284  devctrl_wptr          driver's published DeviceControl write pointer
 *   288  initdata_root_dva     exact root address sent in GFX INIT
 *   296  devctrl_state_dva     shared/noncached ChannelState address
 *   304  devctrl_ring_dva      private/cached DeviceControl ring address
 *   312  uat_ttb0              live context-0 lower TTBAT word
 *   320  uat_ttb1              live context-0 upper TTBAT word
 *   328  sgx_fault_info        SGX + 0x17030 before ASC/UAT cleanup
 *   336  rtkit_last_rx_payload last message received by the RTKit runtime
 *   344  rtkit_last_tx_payload last message sent by the RTKit runtime
 *   352  devctrl_message0      first LE word of slot zero (0x1a on 13.5)
 *   356  devctrl_poll_count    number of nonblocking rptr observations
 *   360  devctrl_service_rc    legacy service result in failure snapshots
 *   364  devctrl_app_messages  legacy serviced-message count
 *   368  rtkit_last_rx_endpoint
 *   372  rtkit_last_tx_endpoint
 *   376  asc_cpu_control       ASC CPU_CONTROL while the peer is owned
 *   380  asc_cpu_status        ASC CPU_STATUS; RUNNING is bit zero
 *   384  asc_a2i_control       AP-to-IOP mailbox FIFO state
 *   388  asc_i2a_control       IOP-to-AP mailbox FIFO state
 *   392  fw_status_halted      selected live FwStatus words
 *   396  fw_status_resume
 *   400  fw_status_unk40
 *   404  fw_status_unk_ctr
 *   408  fw_status_halt_count
 *   416  rtkit_messages_received
 *   420  rtkit_messages_sent
 *   424  rtkit_boot_step
 *   428  rtkit_crashed
 *
 * Flags bit 12 (START_REFUSED) is retained solely so saved v3 records remain
 * decodable. Current drivers never set it and always attempt a normal start.
 */

#define APPLE_AGX_GPU_TELEMETRY_SIGNATURE UINT32_C(0x54475841) /* "AXGT" */

/*
 * Version 5. Any future change MUST append fields at the tail and bump this;
 * no field may ever be moved, resized, or removed, and the value name stays
 * the same so an existing decoder keeps finding the record. `size` (not the
 * name, not the version) says how many bytes are actually present.
 *
 * v1 -> v2 (2026-08-01), append-only: bytes 0..143 are BYTE-IDENTICAL to v1,
 * so every v1 decoder and every saved v1 hex dump keeps working unchanged.
 * v2 adds the power-up forensic block at 144..223.
 * v3 added a start-refusal block at 224..263; those guard fields are retired
 * and zeroed by current drivers while the stage-gate fields remain active.
 * v4 adds the firmware sub-step gate at 264..279.
 * v5 adds the pre-cleanup firmware diagnostic snapshot at 280..431.
 *
 * WHY. The 0.5.0.0 v1 record said, on live J414s hardware:
 *   stage 10 (POWER_UP), terminal/d0_entry/power_up_status 0xC00000A3
 *   (STATUS_DEVICE_NOT_READY), everything upstream SUCCESS.
 * power.c AgxkmdPmgrStatus() maps EVERY apple-pmgr-core BLOCKED return onto
 * that one NTSTATUS, and apple_pmgr_gpu_power_up() has five distinct BLOCKED
 * sites. The record therefore proved the failure was inside power-up and
 * could not say which check, or what register value the check was judging.
 * The v2 block closes that: (power_up_step, power_up_rc) names the exact
 * substep and result class, and pmgr_gpx/pmgr_afr/pmgr_gfx carry the raw
 * PS registers verbatim so the verdict can be re-derived by hand.
 *
 * NO ASC REGISTER IS SAMPLED HERE, DELIBERATELY. The ASC aperture
 * (_CRS descriptor 0, 0x406400000) sits inside the GFX power domain this
 * very step is trying to bring up. Reading it before power-up would not
 * return a diagnostic value, it would take an SError. The registers the
 * failing step is actually waiting on are the three PMGR PS registers, and
 * those are in the always-on PMGR block.
 *
 * v2 -> v3 (2026-08-01), append-only: bytes 0..223 are BYTE-IDENTICAL to v2.
 * v3 adds the legacy guard / active stage-gate block at 224..263.
 *
 * WHY. 0.6.0.0 was the first build that ever returned STATUS_SUCCESS from
 * EvtDeviceD0Entry, which is what makes KMDF run
 * FxPkgPnp::PowerD0StartingConnectInterrupt() and therefore the first build
 * that ever connected AIC line 1146. It took the machine down with an
 * unrelated bugcheck (0x144, boot USB), and there was no way to bisect which
 * stage did it without one boot per attempt, and no way to stop the next boot
 * from repeating it. The v3 block publishes both new mechanisms that fix
 * that: a persisted start-refusal mechanism, now retired, and the registry
 * stage gate, which remains as an opt-in diagnostic tool.
 *
 * v3 -> v4 (2026-08-01), append-only: bytes 0..263 are BYTE-IDENTICAL to v3.
 * v4 adds the firmware-boot sub-step block at 264..279.
 *
 * WHY. `stage` cannot bisect AgxkmdFirmwareBoot(). The whole of firmware boot
 * -- ASC-CPU start, context-0 UAT, RTKit platform init, initdata publication,
 * the RTKit boot handshake, both endpoint starts, GFX INIT and two doorbells
 * -- is ONE stage (12, FIRMWARE_BOOT_ATTEMPTED), because the stage numbers are
 * frozen and monotonic and there is no room to insert between 12 and 13.
 *
 * That was harmless while the calibration gate stopped the start before any of
 * it ran. The moment real calibration blobs exist, every one of those steps
 * runs for the FIRST time in this project's history, in a single attempt, with
 * AIC line 1146 connected -- and `stage 12, status 0x????????` would name none
 * of them. This block sub-divides stage 12 exactly the way the v2
 * `power_up_step` block sub-divides stage 10, and `AgxMaxFirmwareStep` gates it
 * the way `AgxMaxInitStage` gates the stages, so each step costs a `reg add`
 * plus a devnode restart instead of a boot.
 */
/*
 * v6 -> v7 (2026-08-06), append-only: bytes 0..479 are BYTE-IDENTICAL to v6.
 * v7 adds the HwDataB layout probe at 480..711 plus the four RX-channel
 * watermarks.
 *
 * WHY. The KickFW stall (firmware boots, reports healthy, never consumes a
 * message from ANY channel) is explained by HwDataB.io_mappings and
 * HwDataB.sgx_sram_ptr being all-zero: neither m1n1's builder (rust
 * initdata.rs never writes either field) nor this driver (verbatim
 * RtlCopyMemory at firmware.c) fills them, and firmware needs them to reach
 * SGX/MCache/PMGR when it acts on GFX INIT. Before the driver may WRITE 25
 * mapping slots into the copied blob, the derived offsets (io_mappings at
 * +0x640, sgx_sram_ptr at +0x960 -- field arithmetic over the m1n1 Rust
 * builder's #[repr(C)] structs, see
 * cores/agx-hwdata-iomap-core/agx_hwdata_iomap.h) must be MEASURED on a
 * live blob: writing 25 slots at a wrong offset would corrupt whatever is
 * actually there. This block is that measurement, plus raw windows so the
 * verdict can be re-derived by hand.
 *
 * READING THE HWDATA-B LAYOUT PROBE BY HAND (v7)
 * ----------------------------------------------
 * All fields sample the PREBOOT SOURCE blob (the driver's read-only mapping
 * of the hw_data_b aperture) in PrepareHardware, before anything could have
 * written to a copy. Check hwdata_b_probe_flags bit 0 first: 0 means NOTHING
 * ELSE IN THE BLOCK WAS SAMPLED and every zero below is meaningless.
 *
 *   480  hwdata_b_probe_qw0        LE u64 at +0x000; builder wrote
 *                                  0x14_00000000
 *   488  hwdata_b_probe_qw8        LE u64 at +0x008; builder wrote
 *                                  0xffc00000
 *   496  hwdata_b_probe_ts_base    LE u64 at +0x028; builder wrote
 *                                  0xffffffae10000000
 *   504  hwdata_b_probe_sgx_sram_ptr  LE u64 at +0x960; predicted 0
 *   512  hwdata_b_probe_flags      bit0 SAMPLED, bit1 LENGTH_OK,
 *                                  bit2 CHIP_ANCHOR_OK, bit3 WINDOW_ZERO
 *   516  hwdata_b_probe_chip_id    LE u32 at +0x968; MUST read 0x6020.
 *                                  THE anchor: it is the field immediately
 *                                  after the bytes the fix will write.
 *   520  hwdata_b_probe_base_clock_khz    LE u32 at +0x9a8; builder wrote
 *                                         24000
 *   524  hwdata_b_probe_power_sample_period  LE u32 at +0x9ac; hw cfg says 8
 *   528  hwdata_b_probe_prefix_nonzero  nonzero bytes in [0x30,0x640);
 *                                  predicted 0 (pad + unwritten yuv tables)
 *   532  hwdata_b_probe_iomap_nonzero   nonzero bytes in [0x640,0x968);
 *                                  predicted 0 -- THE defect measurement:
 *                                  0 with anchors OK == io_mappings and
 *                                  sgx_sram_ptr are genuinely unpopulated
 *   536  hwdata_b_probe_slot_bitmap     bit i = io_mappings slot i has any
 *                                  nonzero byte; predicted 0
 *   540  hwdata_b_probe_first_nonzero   first nonzero offset in
 *                                  [0x30,0x1884), 0xffffffff if none;
 *                                  predicted 0x968 (chip_id itself)
 *   544  hwdata_b_probe_window_640[32]  raw bytes 0x640..0x660
 *                                  (io_mappings[0] verbatim)
 *   576  hwdata_b_probe_window_958[96]  raw bytes 0x958..0x9b8 (tail of
 *                                  slot 24, sgx_sram_ptr, chip_id, the
 *                                  written-constants run through
 *                                  power_sample_period). Predicted, from
 *                                  m1n1 initdata.rs:445-455 with t6020
 *                                  unk_454 = 0: 16 zero bytes, then
 *                                  20 60 00 00 / 00*4 / 01 00 00 00 / 00*4 /
 *                                  01 00 00 00 / 01 00 00 00 / 01 00 00 00 /
 *                                  00*4 ... c0 5d 00 00 / 08 00 00 00.
 *
 * VERDICT TABLE. anchors OK + iomap_nonzero 0: offsets are MEASURED, the
 * write is safe, and the KickFW-stall root cause is confirmed unpopulated.
 * chip_id != 0x6020 at +0x968: the derived layout is WRONG -- nothing may
 * write to the blob until window_958 says where the real boundary is.
 * iomap_nonzero != 0 with anchors OK: something already fills io_mappings
 * and the root-cause analysis is wrong; window_640 says what is there.
 *
 * CHANNEL WATERMARKS (v7, tail). Read with chan_watermarks_sampled: bit 0
 * EVENT, bit 1 FWLOG, bit 2 KTRACE, bit 3 STATS -- a clear bit means that
 * channel's state was not addressable and its two fields are meaningless.
 * Sampled in the same pre-cleanup snapshot as the v5 block. The sharpened
 * io_mappings prediction: FWLOG wptr stays 0 -- firmware that cannot reach
 * its MMIO ranges never gets far enough to log. A NONZERO fwlog wptr with
 * devctrl rptr still 0 would REFUTE the io_mappings theory and point back
 * at the doorbell/channel path.
 *
 *   672  chan_event_rptr   676  chan_event_wptr
 *   680  chan_fwlog_rptr   684  chan_fwlog_wptr
 *   688  chan_ktrace_rptr  692  chan_ktrace_wptr
 *   696  chan_stats_rptr   700  chan_stats_wptr
 *   704  chan_watermarks_sampled
 */
#define APPLE_AGX_GPU_TELEMETRY_VERSION 7u
#define APPLE_AGX_GPU_TELEMETRY_VALUE L"AppleAgxGpuStartTelemetryV1"
/* Frozen-name copy of a failing D0Entry. It remains useful independently of
 * the retired start-refusal mechanism. */
#define APPLE_AGX_GPU_FIRST_FAILURE_TELEMETRY_VALUE \
    L"AppleAgxGpuFirstFailureTelemetryV1"

/*
 * First completion-path failure in the current device lifetime.  Unlike the
 * start record, this is written from the PASSIVE completion work item after
 * the terminal outcome and recovery decision are known.  It deliberately
 * contains only scalars already captured by the driver; publishing it never
 * maps memory or dereferences a user/kernel alias.
 *
 * `generation` and `valid` are the final two fields and are published in that
 * order after a full memory barrier.  A reader must require valid == 1.  The
 * in-memory record is first-wins, so a later recovery or secondary protocol
 * error cannot erase the event which originally lost the device.
 */
#define APPLE_AGX_GPU_COMPLETION_FAILURE_SIGNATURE \
    UINT32_C(0x46434741) /* "AGCF" */
#define APPLE_AGX_GPU_COMPLETION_FAILURE_VERSION 1u
#define APPLE_AGX_GPU_COMPLETION_FAILURE_TELEMETRY_VALUE \
    L"AppleAgxGpuLastCompletionFailureV1"
#define APPLE_AGX_GPU_COMPLETION_OUTCOME_NOT_OBSERVED UINT32_C(0xffffffff)

enum apple_agx_gpu_completion_poison_reason {
    APPLE_AGX_GPU_COMPLETION_POISON_NONE = 0,
    APPLE_AGX_GPU_COMPLETION_POISON_TERMINAL_FAULT = 1,
    APPLE_AGX_GPU_COMPLETION_POISON_TERMINAL_TIMEOUT = 2,
    APPLE_AGX_GPU_COMPLETION_POISON_TERMINAL_CHANNEL_ERROR = 3,
    APPLE_AGX_GPU_COMPLETION_POISON_MAILBOX_OVERFLOW = 4,
    APPLE_AGX_GPU_COMPLETION_POISON_DEVICE_CONTROL = 5,
    APPLE_AGX_GPU_COMPLETION_POISON_ALLOCATION = 6,
    APPLE_AGX_GPU_COMPLETION_POISON_RTKIT_MESSAGE = 7,
    APPLE_AGX_GPU_COMPLETION_POISON_CHANNEL_LAYOUT = 8,
    APPLE_AGX_GPU_COMPLETION_POISON_SHARED_BACKING = 9,
    APPLE_AGX_GPU_COMPLETION_POISON_STAMP_PREPARE = 10,
    APPLE_AGX_GPU_COMPLETION_POISON_EVENT_DECODE = 11,
    APPLE_AGX_GPU_COMPLETION_POISON_SUBMISSION_BOUNDARY = 12,
    APPLE_AGX_GPU_COMPLETION_POISON_COMPLETION_APPLY = 13,
    APPLE_AGX_GPU_COMPLETION_POISON_EVENT_COMMIT = 14,
    APPLE_AGX_GPU_COMPLETION_POISON_OUTCOME_DISPATCH = 15,
    APPLE_AGX_GPU_COMPLETION_POISON_CHANNEL_OUTCOME_DISPATCH = 16,
};

struct apple_agx_gpu_completion_failure_v1 {
    uint64_t fault_info;
    uint64_t fault_address;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t poison_reason;
    int32_t poison_status;
    int32_t poison_rc;

    uint32_t terminal_kind; /* 0=none, 1=FAULT, 2=TIMEOUT, 3=CHANNEL_ERROR */
    uint32_t terminal_pipe_type;
    uint32_t terminal_slot;
    uint32_t terminal_value;
    uint32_t terminal_observed_stamp;
    int32_t terminal_timeout_slot;
    uint32_t terminal_fired_count;
    uint32_t terminal_fired_stamp0;

    int32_t recovery_status;
    uint32_t outcome_succeeded;
    uint32_t outcome_fault;
    int32_t dispatcher_status;
    int32_t boundary_status;
    uint32_t reserved0;

    /* Publish generation first and valid last. */
    uint32_t generation;
    uint32_t valid;
};

/* Exact first failure inside the three operations currently collapsed into
 * AGCF poison reason COMPLETION_APPLY. This is a separate value so the frozen
 * 104-byte AGCF ABI does not change. Owner details are populated only for a
 * PREPARE/ERR_OWNER result; drain fields make an identically-valued
 * DRAIN_ERR_STALE independently diagnosable. All fields are captured scalars;
 * owner_pointer_present reports existence only and never exposes an address. */
#define APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_SIGNATURE \
    UINT32_C(0x46414741) /* "AGAF" */
#define APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_VERSION 1u
#define APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_TELEMETRY_VALUE \
    L"AppleAgxGpuLastCompletionApplyFailureV1"
#define APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_NO_SLOT UINT32_C(0xffffffff)

enum apple_agx_gpu_completion_apply_failure_stage {
    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_NONE = 0,
    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_PREPARE = 1,
    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_APPLY = 2,
    APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_DRAIN_ADVANCE = 3,
};

enum apple_agx_gpu_owner_failure_reason {
    APPLE_AGX_GPU_OWNER_FAILURE_NONE = 0,
    APPLE_AGX_GPU_OWNER_FAILURE_DUP_TOKEN = 1,
    APPLE_AGX_GPU_OWNER_FAILURE_NOT_FOUND = 2,
    APPLE_AGX_GPU_OWNER_FAILURE_IDENTITY_MISMATCH = 3,
    APPLE_AGX_GPU_OWNER_FAILURE_BAD_STATE = 4,
    APPLE_AGX_GPU_OWNER_FAILURE_TERMINAL_OUTCOME_MISMATCH = 5,
};

struct apple_agx_gpu_completion_apply_failure_v1 {
    /* Keep all 64-bit fields first so the binary ABI has no implicit padding. */
    uint64_t action_token;
    uint64_t owner0_token;
    uint64_t owner1_token;
    uint64_t drain_entry_offset;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t failure_stage;
    int32_t failure_rc;
    uint32_t owner_failure_reason;
    uint32_t action_queue_id;
    uint32_t action_queue_generation;
    uint32_t action_kind;
    uint32_t action_fault;
    uint32_t token_match_count;

    uint32_t owner0_slot;
    uint32_t owner0_state;
    uint32_t owner0_queue_id;
    uint32_t owner0_queue_generation;
    uint32_t owner0_succeeded;
    uint32_t owner0_fault;
    uint32_t owner0_pointer_present;

    uint32_t owner1_slot;
    uint32_t owner1_state;
    uint32_t owner1_queue_id;
    uint32_t owner1_queue_generation;
    uint32_t owner1_succeeded;
    uint32_t owner1_fault;
    uint32_t owner1_pointer_present;

    uint32_t queue_record_slot;
    uint32_t queue_record_state;
    uint32_t queue_record_queue_id;
    uint32_t queue_record_queue_generation;
    uint32_t queue_record_pipe_mask;
    uint32_t queue_record_pipe_done_mask;
    uint32_t queue_record_fault;
    uint32_t queue_record_out_sync_count;
    uint32_t queue_record_target_stamp[3];

    uint32_t drain_transaction_state;
    uint32_t drain_result_kind;
    uint32_t drain_ring_count;
    uint32_t drain_message_size;
    uint32_t drain_before_rptr;
    uint32_t drain_before_wptr;
    uint32_t drain_after_rptr;
    uint32_t drain_pending_count;
    uint32_t drain_published_wptr;
    uint32_t drain_live_rptr;
    uint32_t drain_live_wptr;
    uint32_t drain_live_state_valid;

    /* Publish generation first and valid last. */
    uint32_t generation;
    uint32_t valid;
};

/*
 * Registry knobs, read from the driver's own software key (or its
 * `Parameters` subkey, which wins when it exists). All are REG_DWORD and
 * all are absent by default -- a driver that reads no knob cannot be
 * bisected without a boot, which is exactly the problem they solve.
 */
#define APPLE_AGX_GPU_MAX_INIT_STAGE_VALUE L"AgxMaxInitStage"
/*
 * INCLUSIVE cap on enum apple_agx_gpu_firmware_step, i.e. on how far
 * AgxkmdFirmwareBoot() may get. Absent means "no cap"; 0 means "do not run
 * firmware boot at all", which is what AgxMaxInitStage=11 already achieves
 * more cheaply.
 */
#define APPLE_AGX_GPU_MAX_FIRMWARE_STEP_VALUE L"AgxMaxFirmwareStep"
/*
 * Bring-up stage.
 *
 * VALUES ARE APPENDED, NEVER INSERTED. A stage number that has ever been
 * published is frozen forever: an offline decoder, a saved boot log, and a
 * screenshot of a previous boot all mean the same thing by the same number.
 * Add new stages at the end of the enum and give them the next free value.
 *
 * The numbers are monotonically increasing along the actual start sequence,
 * so `stage` alone tells you how far the devnode got.
 */
enum apple_agx_gpu_stage {
    APPLE_AGX_GPU_STAGE_NONE = 0,

    /* --- EvtDeviceAdd --- */
    APPLE_AGX_GPU_STAGE_DEVICE_ADD = 1,

    /* --- EvtDevicePrepareHardware --- */
    /* Entered, before anything was examined. */
    APPLE_AGX_GPU_STAGE_PREPARE_ENTERED = 2,
    /* The 8 memory + 1 interrupt _CRS contract was collected and validated. */
    APPLE_AGX_GPU_STAGE_RESOURCES_COLLECTED = 3,
    /* The interrupt descriptor passed the level/exclusive gate. */
    APPLE_AGX_GPU_STAGE_INTERRUPT_VETTED = 4,
    /* Every DRAM-backed carveout was proven absent from OS-managed memory. */
    APPLE_AGX_GPU_STAGE_CARVEOUTS_VERIFIED = 5,
    /* _DSD evaluated and the max-frequency package accepted. */
    APPLE_AGX_GPU_STAGE_DSD_EVALUATED = 6,
    /* All eight MmMapIoSpaceEx calls returned a mapping. */
    APPLE_AGX_GPU_STAGE_APERTURES_MAPPED = 7,
    /* EvtDevicePrepareHardware returned STATUS_SUCCESS. */
    APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE = 8,

    /* --- EvtDeviceD0Entry --- */
    /* Entered. Reaching only this means power-up itself refused. */
    APPLE_AGX_GPU_STAGE_D0_ENTERED = 9,
    /* apple-pmgr-core AFR -> GFX sequence succeeded. */
    APPLE_AGX_GPU_STAGE_POWER_UP = 10,
    /* SGX identity registers read and decoded. */
    APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED = 11,
    /* AgxkmdFirmwareBoot returned; see firmware_status for the outcome. */
    APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED = 12,
    /*
     * The documented fail-open branch ran: firmware could not boot, all four
     * ownership flags were clear, the GPU was powered back down, and D0Entry
     * is about to return STATUS_SUCCESS so Windows keeps rendering on WARP.
     */
    APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN = 13,
    /* apple_pmgr_gpu_power_commit accepted. */
    APPLE_AGX_GPU_STAGE_POWER_COMMITTED = 14,

    /*
     * EvtDeviceD0Entry RETURNED STATUS_SUCCESS.
     *
     * This is the pivot the whole record exists for. If the device is at
     * code 10 / 0xC000009E and the published stage is THIS one (or higher),
     * the driver did everything asked of it and the failure is inside KMDF's
     * own PowerD0StartingConnectInterrupt step -- i.e. IoConnectInterruptEx
     * refused the interrupt. If the published stage is LOWER, the named
     * stage is the real failure and `terminal_status` is the real NTSTATUS
     * that KMDF then overwrote with the 0xC000009E constant.
     */
    APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED = 15,

    /*
     * EvtDeviceD0EntryPostInterruptsEnabled ran. KMDF only invokes that
     * callback after NotifyResourceObjectsD0() -- the interrupt connect --
     * has already succeeded, so this stage is positive proof that
     * IoConnectInterruptEx accepted the interrupt. Stage 15 without stage 16
     * on a failed start is therefore a *proof*, not an inference, that the
     * connect is what failed.
     */
    APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED = 16,

    /*
     * The interrupt remained connected through the telemetry settle window.
     * Reaching 16 but never 17 still identifies a failure during that window,
     * but it never blocks a later start.
     */
    APPLE_AGX_GPU_STAGE_START_SETTLED = 17,
};

/*
 * Firmware-boot sub-step, i.e. how far INSIDE stage 12
 * (FIRMWARE_BOOT_ATTEMPTED) AgxkmdFirmwareBoot() got.
 *
 * Frozen and append-only, exactly like enum apple_agx_gpu_stage, and
 * monotonically increasing along AgxkmdFirmwareBoot()'s actual sequence. A
 * step number is recorded only once that step has COMPLETED, so the published
 * value names the last thing that worked and `firmware_status` is what the
 * next thing returned.
 *
 * THE OWNERSHIP BOUNDARY IS AT STEP 2. From ASC_STARTED onward there is a live
 * coprocessor peer, and every stop -- gated or failed -- must go through
 * AgxkmdFirmwareBootFail() so RTKit/ASC quiesce is PROVEN before any mapping
 * is torn down. Steps 0 and 1 have started no hardware and may return
 * directly.
 *
 * INIT_SENT (10) is the initdata ownership-transfer boundary; from there on
 * firmware may DMA the whole graph (Dev->InitdataPublishedToFirmware).
 */
enum apple_agx_gpu_firmware_step {
    /* AgxkmdFirmwareBoot() was entered and nothing has completed yet. */
    APPLE_AGX_GPU_FW_STEP_NONE = 0,
    /* The three calibration blobs passed the placeholder gate. NO HARDWARE
     * HAS BEEN STARTED at this point -- this is the last safe stop. */
    APPLE_AGX_GPU_FW_STEP_CALIBRATION_ACCEPTED = 1,
    /* AgxkmdRtkitPlatformStartAsc(): the ASC CPU is OUT OF RESET. */
    APPLE_AGX_GPU_FW_STEP_ASC_STARTED = 2,
    /* AgxkmdUatKernelInitialize(): context-0 page tables exist. */
    APPLE_AGX_GPU_FW_STEP_KERNEL_UAT_READY = 3,
    /* AgxkmdRtkitPlatformInitialize(). */
    APPLE_AGX_GPU_FW_STEP_RTKIT_PLATFORM_READY = 4,
    /* AgxkmdInitdataInstantiate(): the graph is built and mapped, but NOT
     * yet handed to firmware. */
    APPLE_AGX_GPU_FW_STEP_INITDATA_BUILT = 5,
    /* AgxkmdHeapRuntimeInitialize(). */
    APPLE_AGX_GPU_FW_STEP_HEAP_RUNTIME_READY = 6,
    /* ntasi_agx_rtkit_transport_boot(): the RTKit EP0 handshake completed. */
    APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED = 7,
    APPLE_AGX_GPU_FW_STEP_GFX_ENDPOINT_STARTED = 8,
    APPLE_AGX_GPU_FW_STEP_DOORBELL_ENDPOINT_STARTED = 9,
    /* The GFX INIT message carrying the initdata root DVA was sent.
     * OWNERSHIP OF THE GRAPH HAS TRANSFERRED. */
    APPLE_AGX_GPU_FW_STEP_INIT_SENT = 10,
    APPLE_AGX_GPU_FW_STEP_DEVCTRL_DOORBELL_SENT = 11,
    APPLE_AGX_GPU_FW_STEP_KICKFW_DOORBELL_SENT = 12,
    /* The asynchronous DeviceControl Initialize token was observed consumed
     * after KickFW. FirmwareBooted may already be TRUE while this is pending. */
    APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED = 13,
};

/* Flags. Bit values are frozen the same way the stage numbers are. */
/* EvtDevicePrepareHardware returned STATUS_SUCCESS at least once. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_PREPARE_SUCCEEDED   UINT32_C(0x00000001)
/*
 * EvtDeviceD0Entry returned STATUS_SUCCESS. Redundant with stage >= 15 on
 * purpose: a single bit is easier to eyeball in a hex dump than an ordering
 * comparison, and the two agreeing is a cheap self-check on the decoder.
 */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED   UINT32_C(0x00000002)
/* EvtDeviceD0EntryPostInterruptsEnabled ran => the interrupt is connected. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_CONNECTED UINT32_C(0x00000004)
/* A CmResourceTypeInterrupt descriptor was present in the translated list. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND     UINT32_C(0x00000008)
/* That descriptor had CM_RESOURCE_INTERRUPT_MESSAGE SET (i.e. it is MSI). */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_MESSAGE   UINT32_C(0x00000010)
/* That descriptor was level-triggered (CM_RESOURCE_INTERRUPT_LATCHED clear). */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL     UINT32_C(0x00000020)
/* CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT was set (GPIO-style). */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY UINT32_C(0x00000040)
/* ShareDisposition == CmResourceShareDeviceExclusive. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE UINT32_C(0x00000080)
/* The driver requested PASSIVE_LEVEL interrupt handling for it. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_PASSIVE   UINT32_C(0x00000100)
/* Firmware boot completed and FirmwareBooted is TRUE. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_BOOTED     UINT32_C(0x00000200)
/* The GPU is powered and the PMGR transaction was committed. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_POWER_COMMITTED     UINT32_C(0x00000400)
/* The documented "degrade to WARP" fail-open branch was taken. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_FAIL_OPEN_TAKEN     UINT32_C(0x00000800)
/*
 * Frozen legacy bit used by historical records. Current drivers never set it.
 */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_START_REFUSED       UINT32_C(0x00001000)
/* The AgxMaxInitStage gate, not a hardware fact, stopped the start. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED         UINT32_C(0x00002000)
/*
 * A WDFINTERRUPT exists for the ASC mailbox line.
 *
 * THIS BIT IS THE 0.6.0.0 POST-MORTEM. The interrupt object is now created in
 * EvtDevicePrepareHardware and ONLY when the mailbox can genuinely be
 * serviced. Clear means KMDF was never asked to connect AIC line 1146, which
 * is the state that makes a fail-open start safe.
 */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED       UINT32_C(0x00004000)
/* The post-interrupt liveness settle timer fired. */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_START_SETTLED       UINT32_C(0x00008000)
/*
 * The AgxMaxFirmwareStep gate, not a hardware fact, stopped firmware boot.
 * Distinct from STAGE_GATED so a deliberate sub-step stop inside stage 12 is
 * never read as a firmware failure.
 */
#define APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED UINT32_C(0x00010000)

/*
 * `handoff_flags` bits (v2). These answer, from one hex dump, the question
 * that firmware and driver have been arguing about in comments since
 * 2026-07-30: are _CRS resources 5-7 real m1n1 calibration data or Mu's
 * zero-filled EfiReservedMemoryType placeholders?
 *
 * The *_MAPPED bits say the aperture exists; the *_NONZERO bits say the
 * bytes are not all zero. MAPPED set with NONZERO clear IS the placeholder
 * signature, measured rather than inferred from _DSD.
 */
#define APPLE_AGX_GPU_HANDOFF_HWDATA_A_MAPPED   UINT32_C(0x00000001)
#define APPLE_AGX_GPU_HANDOFF_HWDATA_B_MAPPED   UINT32_C(0x00000002)
#define APPLE_AGX_GPU_HANDOFF_GLOBALS_MAPPED    UINT32_C(0x00000004)
#define APPLE_AGX_GPU_HANDOFF_HWDATA_A_NONZERO  UINT32_C(0x00000008)
#define APPLE_AGX_GPU_HANDOFF_HWDATA_B_NONZERO  UINT32_C(0x00000010)
#define APPLE_AGX_GPU_HANDOFF_GLOBALS_NONZERO   UINT32_C(0x00000020)
/* The _DSD property was found and parsed; preboot_handoff_present is real. */
#define APPLE_AGX_GPU_HANDOFF_DSD_READ          UINT32_C(0x00000040)
/* The blobs were sampled at all (i.e. PrepareHardware reached the scan). */
#define APPLE_AGX_GPU_HANDOFF_SAMPLED           UINT32_C(0x00000080)

/*
 * `preboot_handoff_present` sentinel. 0 and 1 are firmware's own answer;
 * this value means the property was absent or unreadable, which is NOT the
 * same as 0 and must never be reported as "placeholders".
 */
#define APPLE_AGX_GPU_HANDOFF_PRESENT_UNKNOWN   UINT32_C(0xffffffff)

/*
 * Fixed-width REG_BINARY record.
 *
 * 64-bit fields lead, then 32-bit, then the byte-sized flags; the tail is
 * padded explicitly so no compiler-inserted padding can exist and no decoder
 * has to guess.
 */
struct apple_agx_gpu_start_telemetry_v1 {
    /* Translated interrupt affinity (KAFFINITY, group 0 low 64 bits). */
    uint64_t interrupt_affinity;
    /* Physical base of the ASC aperture, _CRS descriptor 0. */
    uint64_t asc_physical_address;
    /* Physical base of the SGX aperture, _CRS descriptor 1. */
    uint64_t sgx_physical_address;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    /* enum apple_agx_gpu_stage: the FURTHEST stage reached. */
    uint32_t stage;
    /* APPLE_AGX_GPU_TELEMETRY_FLAG_*. */
    uint32_t flags;

    /*
     * The REAL NTSTATUS the driver last returned, before KMDF overwrote it
     * with STATUS_DEVICE_POWER_FAILURE. STATUS_PENDING (0x00000103) while a
     * callback is still in flight; STATUS_SUCCESS once a callback returned
     * success.
     */
    int32_t terminal_status;

    /* Per-stage statuses. Zero means "that stage was never reached or
     * succeeded"; check `stage` to tell those apart. */
    int32_t prepare_status;       /* EvtDevicePrepareHardware's return */
    int32_t resource_status;      /* AgxkmdCollectResourceContract */
    int32_t interrupt_vet_status; /* the level/exclusive gate */
    int32_t carveout_status;      /* AgxkmdVerifyCarveoutsNotOsOwned */
    int32_t dsd_status;           /* AgxkmdAcpiReadMaxFrequency + set */
    int32_t map_status;           /* the eight MmMapIoSpaceEx calls */
    int32_t d0_entry_status;      /* EvtDeviceD0Entry's return */
    int32_t power_up_status;      /* AgxkmdPowerUp */
    int32_t identity_status;      /* AgxkmdParamsMeasureIdentity */
    int32_t firmware_status;      /* AgxkmdFirmwareBoot */
    int32_t power_down_status;    /* AgxkmdPowerDown on an abort path */
    int32_t power_commit_status;  /* AgxkmdPowerCommit */

    /* Translated interrupt descriptor facts, verbatim. */
    uint32_t interrupt_vector; /* u.Interrupt.Vector -- the GSIV/vector */
    /*
     * u.Interrupt.Level -- the IRQL the arbiter assigned.
     *
     * THIS IS THE FIELD THAT SETTLES THE PASSIVE-HANDLING QUESTION. A
     * KMDF passive-level interrupt is connected with CONNECT_FULLY_SPECIFIED
     * and Irql = SynchronizeIrql = PASSIVE_LEVEL, and wdm.h requires
     * SynchronizeIrql >= the interrupt's own IRQL. A non-zero value here
     * means the interrupt's real IRQL is a DIRQL, so it can never be
     * legally passive-handled -- that is only available to secondary
     * (GPIO-backed) interrupts, whose translated Level is PASSIVE_LEVEL.
     */
    uint32_t interrupt_level;
    uint32_t interrupt_flags;             /* CM_RESOURCE_INTERRUPT_* */
    uint32_t interrupt_share_disposition; /* CM_SHARE_DISPOSITION */
    uint32_t interrupt_group;             /* processor group */
    /* How many CmResourceTypeInterrupt / CmResourceTypeMemory descriptors
     * the translated list actually held. */
    uint32_t interrupt_count;
    uint32_t memory_count;

    /* Max GPU frequency taken from _DSD, in kHz. Zero if _DSD failed. */
    uint32_t max_frequency_khz;
    /* ntasi_agx_initdata_g14x_v13_5_handoff_validate()'s rc, cast to
     * uint32_t. Zero means the preboot initdata was IDENTIFIED as this
     * driver's own G14X/13.5 graph -- not merely found to be non-zero.
     *
     * The distinction is the whole point of the value, so read it by name and
     * not as "did it fire":
     *   -2 PLACEHOLDER  Mu's zero-filled pages; the expected stop when m1n1
     *                   did not publish the handoff.
     *   -3 STAMP        no stamp, or a corrupt one.
     *   -4 VARIANT      m1n1 filled these pages with initdata for a DIFFERENT
     *                   GPU variant or firmware ABI. Not benign: this is the
     *                   value that stands between the boot and an
     *                   unrecoverable GPU firmware crash.
     *   -5 INCOHERENT   the three apertures came from different runs.
     *   -6 CONTENT      payload bytes disagree with their own stamped CRC32.
     *
     * The field width and offset are unchanged; only the meaning of the
     * nonzero values is now finer. */
    uint32_t calibration_rc;

    /* Firmware ownership flags sampled at the fail-open decision, in the
     * exact order AgxkmdEvtDeviceD0Entry tests them. All four zero is what
     * makes the fail-open branch reachable. */
    uint8_t asc_cpu_started;
    uint8_t rtkit_initialized;
    uint8_t kernel_uat_ready;
    uint8_t initdata_published;

    /* How many times this record has been published in this boot. Useful
     * for telling a re-start from a first start. */
    uint32_t publish_count;

    /* Explicit tail padding: the struct is 8-byte aligned, so without this
     * the compiler would insert 4 invisible bytes a decoder has to guess. */
    uint32_t reserved0;

    /* ----------------------------------------------------------------
     * VERSION 2 APPENDS BELOW THIS LINE. Offset 144 onward. Nothing above
     * may move; `size` and `version` tell a decoder whether this block is
     * present at all.
     * ---------------------------------------------------------------- */

    /*
     * enum apple_pmgr_gpu_up_step (cores/apple-pmgr-core/apple_pmgr.h): WHICH
     * substep of apple_pmgr_gpu_power_up() produced power_up_rc.
     *
     * This is the field that settles a stage-10 STATUS_DEVICE_NOT_READY. The
     * five BLOCKED sites are steps 3 (GPX all-ones/dead aperture), 4 (GPX
     * DEV_DISABLE), 5 (GPX PS_TARGET not one of 0/4/0xf), 6 (GPX PS_ACTUAL
     * neither CLKGATE nor ACTIVE), 8 (AFR PS_TARGET invalid), 11 (the AFR
     * PS_MIN=4 program did not stick), 12 (AFR activate refused) and 13 (GFX
     * activate refused). 15 means power-up completed.
     */
    uint32_t power_up_step;
    /*
     * enum apple_pmgr_transition_result, VERBATIM and un-mapped: 0 OK,
     * -2 BLOCKED, -3 TIMEOUT, -5 IO, -6 RECOVERY_REQUIRED, -1 INVALID.
     * Together with power_up_step this is a complete discriminator; the
     * NTSTATUS in power_up_status is the lossy projection of it.
     */
    int32_t power_up_rc;

    /* The three PMGR PS registers, exactly as read, before any interpretation.
     * Decode with the field layout in apple_pmgr.h: PS_MIN 19:16,
     * DEV_DISABLE bit 10, PS_ACTUAL 7:4, PS_TARGET 3:0. */
    uint32_t pmgr_gpx;           /* PMGR + 0x000, the always-on parent */
    uint32_t pmgr_afr;           /* PMGR + 0x100, as first read */
    uint32_t pmgr_afr_after_min; /* PMGR + 0x100 re-read after PS_MIN=4 */
    uint32_t pmgr_gfx;           /* PMGR + 0x108, as first read */
    /* The exact snapshot the failing step judged (may be a later poll
     * sample than the three above). */
    uint32_t pmgr_observed;
    /* Microseconds polled by the change that produced power_up_rc. Equal to
     * APPLE_PMGR_LINUX_POLL_TIMEOUT_US (100) on a TIMEOUT. */
    uint32_t pmgr_poll_us;
    /* The PMGR aperture the driver actually derived from _CRS descriptor 1.
     * Proves SGX+0xe80000 landed where t602x-pmgr.dtsi says pmgr_gfx is,
     * which is what makes the three registers above trustworthy. */
    uint32_t pmgr_offset;
    uint32_t pmgr_length;

    /* APPLE_AGX_GPU_HANDOFF_*. */
    uint32_t handoff_flags;
    /* _DSD ntasp,preboot-handoff-present, or
     * APPLE_AGX_GPU_HANDOFF_PRESENT_UNKNOWN (0xffffffff) if not readable. */
    uint32_t preboot_handoff_present;
    /* ntasi_agx_dsd_parse_preboot_handoff_present()'s NTSTATUS projection.
     * Non-success here is diagnostic only and never fails the start. */
    int32_t preboot_handoff_status;

    /*
     * Additive 32-bit sums of the three published calibration apertures,
     * over their FULL _CRS length. Zero with the matching *_MAPPED bit set
     * means "all bytes zero", i.e. the firmware placeholder, measured
     * directly rather than taken on _DSD's word.
     */
    uint32_t hwdata_a_checksum;
    uint32_t hwdata_b_checksum;
    uint32_t globals_checksum;
    uint32_t hwdata_a_length;
    uint32_t hwdata_b_length;
    uint32_t globals_length;

    /* Keeps the record 8-byte aligned with no implicit padding. */
    uint32_t reserved1;

    /* ----------------------------------------------------------------
     * VERSION 3 APPENDS BELOW THIS LINE. Offset 224 onward. Nothing above
     * may move.
     * ---------------------------------------------------------------- */

    /* Frozen legacy fields. Current drivers publish zero. */
    uint32_t start_guard_flags;
    uint32_t start_guard_attempts;
    uint32_t start_guard_unclean;
    uint32_t start_guard_refusals;
    /* 1 when AgxMaxInitStage exists in the registry, 0 when absent. */
    uint32_t stage_gate_present;
    /* The last enum apple_agx_gpu_stage the gate permits, INCLUSIVE. */
    uint32_t stage_gate_max_stage;
    /* The stage the gate refused to run, or 0 when it refused nothing. */
    uint32_t gate_stopped_stage;
    /* 1 iff WdfInterruptCreate was called for the ASC mailbox line. */
    uint32_t mailbox_interrupt_created;
    /* Frozen legacy field. Current drivers publish zero. */
    int32_t start_guard_status;
    uint32_t reserved2;

    /* ----------------------------------------------------------------
     * VERSION 4 APPENDS BELOW THIS LINE. Offset 264 onward. Nothing above
     * may move.
     * ---------------------------------------------------------------- */

    /*
     * enum apple_agx_gpu_firmware_step: the furthest sub-step of
     * AgxkmdFirmwareBoot() that COMPLETED. Meaningful only when
     * stage >= 12 (FIRMWARE_BOOT_ATTEMPTED); zero otherwise.
     *
     * Read together with `firmware_status` (offset 84): this field names the
     * last thing that worked, that field is what the next thing returned.
     */
    uint32_t firmware_step;
    /* 1 when AgxMaxFirmwareStep exists in the registry, 0 when absent. */
    uint32_t firmware_step_gate_present;
    /* The last enum apple_agx_gpu_firmware_step the gate permits, INCLUSIVE. */
    uint32_t firmware_step_gate_max;
    /*
     * The first firmware step the gate refused to run, or 0 when it refused
     * nothing. Non-zero here with FLAG_FIRMWARE_STEP_GATED set means the stop
     * was DELIBERATE and `firmware_status` is the synthetic gate status, not a
     * hardware verdict.
     */
    uint32_t firmware_gate_stopped_step;

    /* ----------------------------------------------------------------
     * VERSION 5 APPENDS BELOW THIS LINE. Offset 280 onward. Nothing above
     * may move. This is a pre-cleanup snapshot: firmware.c records it while
     * ASC, UAT and every initdata allocation are still owned and addressable.
     * ---------------------------------------------------------------- */

    uint32_t devctrl_rptr;
    uint32_t devctrl_wptr;
    uint64_t initdata_root_dva;
    uint64_t devctrl_state_dva;
    uint64_t devctrl_ring_dva;
    uint64_t uat_ttb0;
    uint64_t uat_ttb1;
    uint64_t sgx_fault_info;
    uint64_t rtkit_last_rx_payload;
    uint64_t rtkit_last_tx_payload;
    uint32_t devctrl_message0;
    uint32_t devctrl_poll_count;
    int32_t devctrl_service_rc;
    uint32_t devctrl_app_messages;
    uint32_t rtkit_last_rx_endpoint;
    uint32_t rtkit_last_tx_endpoint;
    uint32_t asc_cpu_control;
    uint32_t asc_cpu_status;
    uint32_t asc_a2i_control;
    uint32_t asc_i2a_control;
    uint32_t fw_status_halted;
    uint32_t fw_status_resume;
    uint32_t fw_status_unk40;
    uint32_t fw_status_unk_ctr;
    uint64_t fw_status_halt_count;
    uint32_t rtkit_messages_received;
    uint32_t rtkit_messages_sent;
    uint32_t rtkit_boot_step;
    uint32_t rtkit_crashed;

    /* ----------------------------------------------------------------
     * VERSION 6 APPENDS BELOW THIS LINE. Offset 432 onward. Nothing above
     * may move. These are the exact powered ASC/PMGR values on the two sides
     * of the CPU_CONTROL.RUN write in AgxkmdRtkitPlatformStartAsc(). They
     * distinguish an inherited live/stopped core, a RUN write that did not
     * stick, and a power-domain transition at the release boundary from a
     * later RTKit protocol failure. The record is observational only.
     * ---------------------------------------------------------------- */

    uint32_t asc_start_cpu_control_before;
    uint32_t asc_start_cpu_status_before;
    uint32_t asc_start_a2i_control_before;
    uint32_t asc_start_i2a_control_before;
    uint32_t asc_start_cpu_control_after;
    uint32_t asc_start_cpu_status_after;
    uint32_t asc_start_a2i_control_after;
    uint32_t asc_start_i2a_control_after;
    uint32_t asc_start_pmgr_gpx;
    uint32_t asc_start_pmgr_afr;
    uint32_t asc_start_pmgr_gfx;
    uint32_t reserved3;

    /* ----------------------------------------------------------------
     * VERSION 7 APPENDS BELOW THIS LINE. Offset 480 onward. Nothing above
     * may move. The HwDataB layout probe: read-only measurements of the
     * preboot hw_data_b blob at the DERIVED io_mappings/sgx_sram_ptr
     * offsets, taken in PrepareHardware next to the existing checksums.
     * See "READING THE HWDATA-B LAYOUT PROBE BY HAND (v7)" above for every
     * field's predicted value and the verdict table.
     * ---------------------------------------------------------------- */

    uint64_t hwdata_b_probe_qw0;
    uint64_t hwdata_b_probe_qw8;
    uint64_t hwdata_b_probe_ts_base;
    uint64_t hwdata_b_probe_sgx_sram_ptr;
    uint32_t hwdata_b_probe_flags;
    uint32_t hwdata_b_probe_chip_id;
    uint32_t hwdata_b_probe_base_clock_khz;
    uint32_t hwdata_b_probe_power_sample_period;
    uint32_t hwdata_b_probe_prefix_nonzero;
    uint32_t hwdata_b_probe_iomap_nonzero;
    uint32_t hwdata_b_probe_slot_bitmap;
    uint32_t hwdata_b_probe_first_nonzero;
    uint8_t hwdata_b_probe_window_640[32];
    uint8_t hwdata_b_probe_window_958[96];

    /* Pre-cleanup RX-channel watermarks; chan_watermarks_sampled bit i
     * (0 EVENT, 1 FWLOG, 2 KTRACE, 3 STATS) gates each pair. */
    uint32_t chan_event_rptr;
    uint32_t chan_event_wptr;
    uint32_t chan_fwlog_rptr;
    uint32_t chan_fwlog_wptr;
    uint32_t chan_ktrace_rptr;
    uint32_t chan_ktrace_wptr;
    uint32_t chan_stats_rptr;
    uint32_t chan_stats_wptr;
    uint32_t chan_watermarks_sampled;
    uint32_t reserved4;
};

/* hwdata_b_probe_flags bits. SAMPLED without LENGTH_OK means the blob was
 * shorter than the derived layout and only the flags field is meaningful. */
#define APPLE_AGX_GPU_HWDATA_B_PROBE_SAMPLED        UINT32_C(0x00000001)
#define APPLE_AGX_GPU_HWDATA_B_PROBE_LENGTH_OK      UINT32_C(0x00000002)
#define APPLE_AGX_GPU_HWDATA_B_PROBE_CHIP_ANCHOR_OK UINT32_C(0x00000004)
#define APPLE_AGX_GPU_HWDATA_B_PROBE_WINDOW_ZERO    UINT32_C(0x00000008)

/* hwdata_b_probe_first_nonzero when every byte in [0x30,0x1884) is zero.
 * Distinct from 0, which would be a real offset. */
#define APPLE_AGX_GPU_HWDATA_B_PROBE_NO_NONZERO UINT32_C(0xffffffff)

/* chan_watermarks_sampled bits. */
#define APPLE_AGX_GPU_CHAN_SAMPLED_EVENT  UINT32_C(0x00000001)
#define APPLE_AGX_GPU_CHAN_SAMPLED_FWLOG  UINT32_C(0x00000002)
#define APPLE_AGX_GPU_CHAN_SAMPLED_KTRACE UINT32_C(0x00000004)
#define APPLE_AGX_GPU_CHAN_SAMPLED_STATS  UINT32_C(0x00000008)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_agx_gpu_completion_failure_v1) == 104u,
               "AGCF ABI size drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        fault_info) == 0u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        fault_address) == 8u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        signature) == 16u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        poison_reason) == 28u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        terminal_kind) == 40u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        recovery_status) == 72u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        dispatcher_status) == 84u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        generation) == 96u, "AGCF offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_completion_failure_v1,
                        valid) == 100u, "AGCF offset drift");
_Static_assert(sizeof(struct apple_agx_gpu_start_telemetry_v1) == 712u,
               "AXGT ABI size changed without a version bump");
/* v6's total size, retained as the offset at which v7's HwDataB layout
 * probe begins. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_probe_qw0) == 480u,
               "v7 fields must begin exactly where v6 ended");
/* The offsets the v7 hand-decode table quotes, anchored. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_probe_flags) == 512u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_probe_chip_id) == 516u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_probe_iomap_nonzero) == 532u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_probe_window_640) == 544u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_probe_window_958) == 576u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        chan_event_rptr) == 672u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        chan_watermarks_sampled) == 704u,
               "AXGT offset drift");
/* v5's total size, retained as the offset at which v6's release-boundary
 * snapshot begins. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_cpu_control_before) == 432u,
               "v6 fields must begin exactly where v5 ended");
/* v4's total size, retained as the offset at which v5's diagnostic snapshot
 * begins. Every older decoder reads its original prefix unchanged. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_rptr) == 280u,
               "v5 fields must begin exactly where v4 ended");
/* v3's total size, retained as the offset at which v4's appended block
 * begins. A v3 decoder reads exactly the first 264 bytes and stays correct. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        firmware_step) == 264u,
               "v4 fields must begin exactly where v3 ended");
/* v2's total size, retained as the offset at which v3's appended block
 * begins. A v1 decoder reads 144 bytes, a v2 decoder 224, and both stay
 * correct forever. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        start_guard_flags) == 224u,
               "v3 fields must begin exactly where v2 ended");
/*
 * v1's total size, retained as the offset at which v2's appended block
 * begins. A v1 decoder reads exactly the first 144 bytes and is still
 * correct; this assert is what stops an "append" from silently becoming an
 * insert.
 */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        power_up_step) == 144u,
               "v2 fields must begin exactly where v1 ended");
/* Every offset a decoder reads, anchored. Do not delete these. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_affinity) == 0u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_physical_address) == 8u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        sgx_physical_address) == 16u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        signature) == 24u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        version) == 28u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        size) == 32u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        stage) == 36u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        flags) == 40u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        terminal_status) == 44u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        prepare_status) == 48u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        resource_status) == 52u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_vet_status) == 56u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        carveout_status) == 60u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        dsd_status) == 64u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        map_status) == 68u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        d0_entry_status) == 72u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        power_up_status) == 76u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        identity_status) == 80u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        firmware_status) == 84u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        power_down_status) == 88u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        power_commit_status) == 92u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_vector) == 96u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_level) == 100u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_flags) == 104u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_share_disposition) == 108u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_group) == 112u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        interrupt_count) == 116u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        memory_count) == 120u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        max_frequency_khz) == 124u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        calibration_rc) == 128u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_cpu_started) == 132u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_initialized) == 133u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        kernel_uat_ready) == 134u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        initdata_published) == 135u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        publish_count) == 136u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        reserved0) == 140u, "AXGT offset drift");
/* Version 2 block. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        power_up_rc) == 148u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_gpx) == 152u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_afr) == 156u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_afr_after_min) == 160u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_gfx) == 164u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_observed) == 168u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_poll_us) == 172u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_offset) == 176u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        pmgr_length) == 180u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        handoff_flags) == 184u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        preboot_handoff_present) == 188u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        preboot_handoff_status) == 192u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_a_checksum) == 196u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_checksum) == 200u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        globals_checksum) == 204u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_a_length) == 208u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        hwdata_b_length) == 212u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        globals_length) == 216u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        reserved1) == 220u, "AXGT offset drift");
/* Version 3 block. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        start_guard_attempts) == 228u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        start_guard_unclean) == 232u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        start_guard_refusals) == 236u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        stage_gate_present) == 240u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        stage_gate_max_stage) == 244u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        gate_stopped_stage) == 248u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        mailbox_interrupt_created) == 252u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        start_guard_status) == 256u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        reserved2) == 260u, "AXGT offset drift");
/* Version 4 block. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        firmware_step_gate_present) == 268u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        firmware_step_gate_max) == 272u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        firmware_gate_stopped_step) == 276u,
               "AXGT offset drift");
/* Version 5 block. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_wptr) == 284u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        initdata_root_dva) == 288u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_state_dva) == 296u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_ring_dva) == 304u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        uat_ttb0) == 312u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        uat_ttb1) == 320u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        sgx_fault_info) == 328u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_last_rx_payload) == 336u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_last_tx_payload) == 344u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_message0) == 352u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_poll_count) == 356u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_service_rc) == 360u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        devctrl_app_messages) == 364u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_last_rx_endpoint) == 368u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_last_tx_endpoint) == 372u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_cpu_control) == 376u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_cpu_status) == 380u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_a2i_control) == 384u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_i2a_control) == 388u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        fw_status_halted) == 392u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        fw_status_resume) == 396u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        fw_status_unk40) == 400u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        fw_status_unk_ctr) == 404u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        fw_status_halt_count) == 408u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_messages_received) == 416u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_messages_sent) == 420u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_boot_step) == 424u, "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        rtkit_crashed) == 428u, "AXGT offset drift");
/* Version 6 block. */
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_cpu_status_before) == 436u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_a2i_control_before) == 440u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_i2a_control_before) == 444u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_cpu_control_after) == 448u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_cpu_status_after) == 452u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_a2i_control_after) == 456u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_i2a_control_after) == 460u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_pmgr_gpx) == 464u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_pmgr_afr) == 468u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        asc_start_pmgr_gfx) == 472u,
               "AXGT offset drift");
_Static_assert(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                        reserved3) == 476u, "AXGT offset drift");
/* The stage enum's meaning is frozen with the record. These pin the values a
 * decoder must special-case. */
_Static_assert((int)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED == 15,
               "stage values are appended, never renumbered");
_Static_assert((int)APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED == 16,
               "stage values are appended, never renumbered");
_Static_assert((int)APPLE_AGX_GPU_STAGE_START_SETTLED == 17,
               "stage values are appended, never renumbered");
/* The firmware sub-step enum is frozen the same way. These pin the two values
 * an operator has to reason about: the last stop that has started NO hardware,
 * and the point at which initdata ownership transfers to firmware. */
_Static_assert((int)APPLE_AGX_GPU_FW_STEP_CALIBRATION_ACCEPTED == 1,
               "firmware step values are appended, never renumbered");
_Static_assert((int)APPLE_AGX_GPU_FW_STEP_ASC_STARTED == 2,
               "firmware step values are appended, never renumbered");
_Static_assert((int)APPLE_AGX_GPU_FW_STEP_INIT_SENT == 10,
               "firmware step values are appended, never renumbered");
_Static_assert((int)APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED == 13,
               "firmware step values are appended, never renumbered");
#endif

#endif
