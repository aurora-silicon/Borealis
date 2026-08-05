/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the AppleAgxGpu start-telemetry record.
 *
 * This suite exists because the record is read OFFLINE, by a human with a
 * `reg query` hex dump and this header, on a machine with no kernel
 * debugger. Every guarantee that decoder depends on -- fixed size, frozen
 * field offsets, a magic, a version, and append-only stage numbering -- is
 * asserted here as well as in the header's own _Static_asserts, so a change
 * that breaks an existing decoder fails the host gate rather than a boot.
 *
 * The round-trip test deliberately serializes through a raw byte buffer and
 * reads fields back by OFFSET, not by member name: that is exactly what the
 * offline decoder does, and it is the only way this test can catch a layout
 * change that still compiles.
 */

#include "AppleAgxGpuTelemetry.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static uint32_t load32(const unsigned char *bytes, size_t offset)
{
    return (uint32_t)bytes[offset] | ((uint32_t)bytes[offset + 1] << 8) |
           ((uint32_t)bytes[offset + 2] << 16) |
           ((uint32_t)bytes[offset + 3] << 24);
}

static uint64_t load64(const unsigned char *bytes, size_t offset)
{
    return (uint64_t)load32(bytes, offset) |
           ((uint64_t)load32(bytes, offset + 4) << 32);
}

static void test_abi_is_frozen(void)
{
    CHECK(sizeof(struct apple_agx_gpu_start_telemetry_v1) == 480u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_SIGNATURE == 0x54475841u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_VERSION == 6u);
    /* v4 APPENDS at 264, where v3 ended. */
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   firmware_step) == 264u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   firmware_step_gate_present) == 268u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   firmware_step_gate_max) == 272u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   firmware_gate_stopped_step) == 276u);
    /* v5 APPENDS at 280, where v4 ended. */
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   devctrl_rptr) == 280u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   initdata_root_dva) == 288u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   sgx_fault_info) == 328u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   devctrl_message0) == 352u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   asc_cpu_status) == 380u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   fw_status_halt_count) == 408u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   rtkit_crashed) == 428u);
    /* v2 and v3 APPEND. Byte 144 is where v1 ended and where v2 begins;
     * byte 224 is where v2 ended and where v3 begins. A v1 decoder
     * reading only the first 144 bytes, and a v2 decoder reading 224,
     * both stay correct forever. */
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   power_up_step) == 144u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   start_guard_flags) == 224u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   stage_gate_present) == 240u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   gate_stopped_stage) == 248u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   mailbox_interrupt_created) == 252u);

    /* The offsets an offline decoder hard-codes. */
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   signature) == 24u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1, version) == 28u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1, size) == 32u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1, stage) == 36u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1, flags) == 40u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   terminal_status) == 44u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   d0_entry_status) == 72u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   firmware_status) == 84u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   interrupt_vector) == 96u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   interrupt_level) == 100u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   interrupt_flags) == 104u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   calibration_rc) == 128u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   publish_count) == 136u);

    /* The v2 power-up forensic block, which is what names a stage-10
     * STATUS_DEVICE_NOT_READY from a hex dump. */
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   power_up_rc) == 148u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   pmgr_gpx) == 152u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   pmgr_afr) == 156u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   pmgr_afr_after_min) == 160u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   pmgr_gfx) == 164u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   handoff_flags) == 184u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   preboot_handoff_present) == 188u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   hwdata_a_checksum) == 196u);
    CHECK(offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   globals_checksum) == 204u);

    /* No implicit padding anywhere: the declared fields must account for
     * every byte, otherwise a hex dump cannot be read positionally. */
    CHECK(sizeof(struct apple_agx_gpu_start_telemetry_v1) ==
          8u * 3u + 4u * 27u + 1u * 4u + 4u * 2u + 4u * 20u +
          /* v3: ten more 32-bit fields, nothing wider, no padding. */
          4u * 10u +
          /* v4: four more 32-bit fields, still no padding. */
          4u * 4u +
          /* v5: nine 64-bit and twenty 32-bit diagnostic fields. */
          8u * 9u + 4u * 20u +
          /* v6: twelve 32-bit release-boundary fields. */
          4u * 12u);
}

/*
 * Stage values are APPENDED, NEVER INSERTED. Pin every published number.
 * Changing any of these invalidates every previously captured record and
 * every screenshot of one, so it must be a deliberate, test-breaking act.
 */
static void test_stage_numbering_is_append_only(void)
{
    CHECK((int)APPLE_AGX_GPU_STAGE_NONE == 0);
    CHECK((int)APPLE_AGX_GPU_STAGE_DEVICE_ADD == 1);
    CHECK((int)APPLE_AGX_GPU_STAGE_PREPARE_ENTERED == 2);
    CHECK((int)APPLE_AGX_GPU_STAGE_RESOURCES_COLLECTED == 3);
    CHECK((int)APPLE_AGX_GPU_STAGE_INTERRUPT_VETTED == 4);
    CHECK((int)APPLE_AGX_GPU_STAGE_CARVEOUTS_VERIFIED == 5);
    CHECK((int)APPLE_AGX_GPU_STAGE_DSD_EVALUATED == 6);
    CHECK((int)APPLE_AGX_GPU_STAGE_APERTURES_MAPPED == 7);
    CHECK((int)APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE == 8);
    CHECK((int)APPLE_AGX_GPU_STAGE_D0_ENTERED == 9);
    CHECK((int)APPLE_AGX_GPU_STAGE_POWER_UP == 10);
    CHECK((int)APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED == 11);
    CHECK((int)APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED == 12);
    CHECK((int)APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN == 13);
    CHECK((int)APPLE_AGX_GPU_STAGE_POWER_COMMITTED == 14);
    CHECK((int)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED == 15);
    CHECK((int)APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED == 16);
    CHECK((int)APPLE_AGX_GPU_STAGE_START_SETTLED == 17);

    /* The sequence must stay monotonic along the real start order, because
     * the driver publishes `stage` as a high-water mark. */
    CHECK((int)APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE <
          (int)APPLE_AGX_GPU_STAGE_D0_ENTERED);
    CHECK((int)APPLE_AGX_GPU_STAGE_D0_ENTERED <
          (int)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED);
    CHECK((int)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED <
          (int)APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED);
    CHECK((int)APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED <
          (int)APPLE_AGX_GPU_STAGE_START_SETTLED);
}

static void test_flag_bits_are_frozen(void)
{
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_PREPARE_SUCCEEDED == 0x00000001u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED == 0x00000002u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_CONNECTED == 0x00000004u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND == 0x00000008u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_MESSAGE == 0x00000010u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL == 0x00000020u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY == 0x00000040u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE == 0x00000080u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_PASSIVE == 0x00000100u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_BOOTED == 0x00000200u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_POWER_COMMITTED == 0x00000400u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_FAIL_OPEN_TAKEN == 0x00000800u);
    /* v3. */
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_START_REFUSED == 0x00001000u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED == 0x00002000u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED == 0x00004000u);
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_START_SETTLED == 0x00008000u);

    /* Every flag must occupy a distinct bit. */
    {
        uint32_t all =
            APPLE_AGX_GPU_TELEMETRY_FLAG_PREPARE_SUCCEEDED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_CONNECTED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_MESSAGE |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE |
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_PASSIVE |
            APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_BOOTED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_POWER_COMMITTED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_FAIL_OPEN_TAKEN |
            APPLE_AGX_GPU_TELEMETRY_FLAG_START_REFUSED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED |
            APPLE_AGX_GPU_TELEMETRY_FLAG_START_SETTLED;
        unsigned int bits = 0;
        uint32_t scan = all;

        while (scan != 0) {
            bits += (scan & 1u);
            scan >>= 1;
        }
        CHECK(bits == 16u);
    }

    /* v2 handoff bits, frozen the same way. */
    CHECK(APPLE_AGX_GPU_HANDOFF_HWDATA_A_MAPPED == 0x00000001u);
    CHECK(APPLE_AGX_GPU_HANDOFF_HWDATA_B_MAPPED == 0x00000002u);
    CHECK(APPLE_AGX_GPU_HANDOFF_GLOBALS_MAPPED == 0x00000004u);
    CHECK(APPLE_AGX_GPU_HANDOFF_HWDATA_A_NONZERO == 0x00000008u);
    CHECK(APPLE_AGX_GPU_HANDOFF_HWDATA_B_NONZERO == 0x00000010u);
    CHECK(APPLE_AGX_GPU_HANDOFF_GLOBALS_NONZERO == 0x00000020u);
    CHECK(APPLE_AGX_GPU_HANDOFF_DSD_READ == 0x00000040u);
    CHECK(APPLE_AGX_GPU_HANDOFF_SAMPLED == 0x00000080u);
    /* "Unknown" must not collide with firmware's real answers 0 and 1. */
    CHECK(APPLE_AGX_GPU_HANDOFF_PRESENT_UNKNOWN == 0xffffffffu);
}

/*
 * The offline decoding path, end to end: build the exact record the driver
 * would publish for the CURRENT J414s failure, serialize it, and read every
 * interesting field back by offset.
 */
static void test_record_round_trips_through_bytes(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED;
    record.flags = APPLE_AGX_GPU_TELEMETRY_FLAG_PREPARE_SUCCEEDED |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_FAIL_OPEN_TAKEN;
    record.terminal_status = 0;                       /* STATUS_SUCCESS */
    record.d0_entry_status = 0;
    record.firmware_status = (int32_t)0xC0000182;     /* the blob gate */
    record.interrupt_vector = 46u;                    /* GSIV 46 */
    record.interrupt_level = 5u;                      /* a real DIRQL */
    record.memory_count = 8u;
    record.interrupt_count = 1u;
    record.publish_count = 9u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(load32(bytes, 24) == APPLE_AGX_GPU_TELEMETRY_SIGNATURE);
    CHECK(load32(bytes, 28) == APPLE_AGX_GPU_TELEMETRY_VERSION);
    CHECK(load32(bytes, 32) == (uint32_t)sizeof(record));
    CHECK(load32(bytes, 36) ==
          (uint32_t)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED);
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED) != 0);
    /* The whole point: D0Entry succeeded and the interrupt did NOT connect. */
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_CONNECTED) == 0);
    CHECK(load32(bytes, 84) == 0xC0000182u);
    CHECK(load32(bytes, 96) == 46u);
    CHECK(load32(bytes, 100) == 5u);
    CHECK(load32(bytes, 116) == 1u);
    CHECK(load32(bytes, 120) == 8u);
    CHECK(load32(bytes, 136) == 9u);
    CHECK(load64(bytes, 0) == 0u);
}

/*
 * THE FAILURE THIS VERSION EXISTS FOR.
 *
 * Live J414s, driver 0.5.0.0, v1 record: stage 10, terminal /
 * d0_entry_status / power_up_status all 0xC00000A3 (STATUS_DEVICE_NOT_READY),
 * every upstream status SUCCESS. power.c collapses all five of
 * apple_pmgr_gpu_power_up()'s BLOCKED sites onto that one NTSTATUS, so v1
 * could not name the check. Build the v2 record a driver would publish for
 * the leading hypothesis and prove that ONE read distinguishes it from the
 * alternatives -- by offset, exactly as a human with a hex dump would.
 */
static void test_power_up_failure_is_nameable(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_AGX_GPU_STAGE_POWER_UP;
    record.terminal_status = (int32_t)0xC00000A3; /* DEVICE_NOT_READY */
    record.d0_entry_status = (int32_t)0xC00000A3;
    record.power_up_status = (int32_t)0xC00000A3;
    /*
     * GPX arrives CLKGATE/CLKGATE with PS_MIN == 0 -- PS_MIN 19:16 = 0,
     * PS_ACTUAL 7:4 = 4, PS_TARGET 3:0 = 4 -- because nothing on the m1n1
     * boot chain programs apple,min-state. This exact register is what the
     * retired GPX PS_MIN gate refused, and it must now decode as a perfectly
     * ordinary always-on parent: not disabled, target and actual both valid,
     * not a dead aperture.
     */
    record.power_up_step = 6u;   /* GPX_ACTUAL, one of the surviving gates */
    record.power_up_rc = -2;     /* APPLE_PMGR_TRANSITION_BLOCKED */
    record.pmgr_gpx = 0x00000044u;
    record.pmgr_afr = 0x00000000u;
    record.pmgr_gfx = 0x00000000u;
    record.pmgr_offset = 0xe80000u;
    record.pmgr_length = 0x4000u;
    /* And the calibration blobs, measured: mapped, and every byte zero. */
    record.handoff_flags = APPLE_AGX_GPU_HANDOFF_SAMPLED |
                           APPLE_AGX_GPU_HANDOFF_HWDATA_A_MAPPED |
                           APPLE_AGX_GPU_HANDOFF_HWDATA_B_MAPPED |
                           APPLE_AGX_GPU_HANDOFF_GLOBALS_MAPPED |
                           APPLE_AGX_GPU_HANDOFF_DSD_READ;
    record.preboot_handoff_present = 0u;
    record.hwdata_a_length = 0x8000u;
    record.hwdata_b_length = 0x4000u;
    record.globals_length = 0x18000u;

    memcpy(bytes, &record, sizeof(record));

    /* Stage 10 with a non-zero power_up_status is still all v1 told us. */
    CHECK(load32(bytes, 36) == (uint32_t)APPLE_AGX_GPU_STAGE_POWER_UP);
    CHECK(load32(bytes, 76) == 0xC00000A3u);
    /* v2 names the substep and the result class independently. */
    CHECK(load32(bytes, 144) == 6u);
    CHECK((int32_t)load32(bytes, 148) == -2);
    /* And carries the register the substep judged, decodable by field. */
    CHECK(load32(bytes, 152) == 0x00000044u);
    CHECK(((load32(bytes, 152) >> 16) & 0xfu) == 0u);  /* PS_MIN  = 0 */
    CHECK(((load32(bytes, 152) >> 4) & 0xfu) == 4u);   /* PS_ACTUAL = CLKGATE */
    CHECK((load32(bytes, 152) & 0xfu) == 4u);          /* PS_TARGET = CLKGATE */
    CHECK((load32(bytes, 152) & (1u << 10)) == 0u);    /* not DEV_DISABLE */
    CHECK(load32(bytes, 152) != 0xffffffffu);          /* not a dead aperture */
    /* PS_MIN == 0 on GPX is ORDINARY and must never again be a refusal:
     * the retired gate is the only thing that ever read this value as an
     * error, and the surviving gates all pass on this exact register. */
    CHECK(((load32(bytes, 152) >> 16) & 0xfu) != 4u);
    /* The PMGR window it came from, so the value can be trusted. */
    CHECK(load32(bytes, 176) == 0xe80000u);
    CHECK(load32(bytes, 180) == 0x4000u);

    /*
     * The calibration-blob question, answered in the same read: mapped,
     * all-zero, and firmware agrees it published placeholders. This is a
     * DOWNSTREAM fact -- stage 10 never reached the validator -- and the
     * record makes that ordering visible rather than arguable.
     */
    CHECK((load32(bytes, 184) & APPLE_AGX_GPU_HANDOFF_SAMPLED) != 0);
    CHECK((load32(bytes, 184) &
           APPLE_AGX_GPU_HANDOFF_HWDATA_A_NONZERO) == 0);
    CHECK((load32(bytes, 184) &
           APPLE_AGX_GPU_HANDOFF_GLOBALS_NONZERO) == 0);
    CHECK(load32(bytes, 188) == 0u);
    CHECK(load32(bytes, 196) == 0u);   /* hwdata_a sum */
    CHECK(load32(bytes, 204) == 0u);   /* globals sum  */
    CHECK(load32(bytes, 208) == 0x8000u);
    /* identity/firmware were never reached, and say so by staying zero. */
    CHECK(load32(bytes, 80) == 0u);
    CHECK(load32(bytes, 84) == 0u);

    /*
     * The competing explanation -- a mis-mapped PMGR aperture -- produces a
     * DIFFERENT step and an unmistakable register value, so one read
     * separates them.
     */
    memset(&record, 0, sizeof(record));
    record.power_up_step = 3u;   /* GPX_DEAD */
    record.power_up_rc = -2;
    record.pmgr_gpx = 0xffffffffu;
    memcpy(bytes, &record, sizeof(record));
    CHECK(load32(bytes, 144) == 3u);
    CHECK(load32(bytes, 152) == 0xffffffffu);

    /* And a domain that simply never settles is a TIMEOUT, not BLOCKED. */
    memset(&record, 0, sizeof(record));
    record.power_up_step = 13u;  /* GFX_ACTIVATE */
    record.power_up_rc = -3;     /* TIMEOUT */
    record.pmgr_poll_us = 100u;
    memcpy(bytes, &record, sizeof(record));
    CHECK(load32(bytes, 144) == 13u);
    CHECK((int32_t)load32(bytes, 148) == -3);
    CHECK(load32(bytes, 172) == 100u);
}

/*
 * The passive-handling verdict, encoded as a decision the record supports.
 *
 * A KMDF passive-level interrupt is connected with
 * Irql = SynchronizeIrql = PASSIVE_LEVEL, and wdm.h requires SynchronizeIrql
 * to be >= the interrupt's own IRQL. So passive handling is legal only when
 * the translated descriptor's Level is PASSIVE_LEVEL (0), which is the
 * secondary/GPIO case. The record carries both facts.
 */
static int passive_handling_is_legal(
    const struct apple_agx_gpu_start_telemetry_v1 *record)
{
    if ((record->flags & APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND) == 0)
        return 0;
    return record->interrupt_level == 0u;
}

static void test_passive_handling_verdict(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;

    /* The J414s GPU line: a primary AIC line, DIRQL, level, exclusive. */
    memset(&record, 0, sizeof(record));
    record.flags = APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE;
    record.interrupt_vector = 46u;
    record.interrupt_level = 5u;
    CHECK(!passive_handling_is_legal(&record));
    CHECK((record.flags &
           APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_MESSAGE) == 0);
    CHECK((record.flags &
           APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY) == 0);

    /* A GPIO-backed secondary interrupt (what AppleSpi3Diag has) is the one
     * shape that may legally be passive-handled. */
    memset(&record, 0, sizeof(record));
    record.flags = APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY;
    record.interrupt_level = 0u;
    CHECK(passive_handling_is_legal(&record));
}

/*
 * The v3 block, read exactly the way the operator reads it after a machine
 * that would not boot: by byte offset out of a `reg query` hex dump.
 *
 * The scenario is the one 0.7.0.0 exists to make survivable: a previous
 * start armed the crash guard and never reached its settle point, so this
 * start refused and did nothing at all.
 */
static void test_v3_start_guard_block_is_decodable(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_AGX_GPU_STAGE_PREPARE_ENTERED;
    record.terminal_status = (int32_t)0xC0000120; /* STATUS_CANCELLED */
    record.flags = APPLE_AGX_GPU_TELEMETRY_FLAG_START_REFUSED;
    /* NTASI_AGX_START_GUARD_FLAG_ARMED | _REFUSED */
    record.start_guard_flags = 0x00000003u;
    record.start_guard_attempts = 1u;
    record.start_guard_unclean = 1u;
    record.start_guard_refusals = 1u;
    record.stage_gate_present = 0u;
    record.stage_gate_max_stage = 0u;
    record.gate_stopped_stage = 0u;
    record.mailbox_interrupt_created = 0u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(load32(bytes, 32) == 480u);
    CHECK(load32(bytes, 28) == 6u);
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_START_REFUSED) != 0);
    CHECK(load32(bytes, 44) == 0xC0000120u);
    CHECK(load32(bytes, 224) == 0x00000003u);
    CHECK(load32(bytes, 228) == 1u);
    CHECK(load32(bytes, 232) == 1u);
    CHECK(load32(bytes, 236) == 1u);
    /*
     * The decisive fact, and the one the 0.6.0.0 post-mortem needed: no
     * WDFINTERRUPT was created, so KMDF was never asked to connect AIC line
     * 1146. A refused start cannot have armed the mailbox.
     */
    CHECK(load32(bytes, 252) == 0u);
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED) == 0);
    /* A refusal is not a gate stop, and the record keeps them apart. */
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED) == 0);
    CHECK(load32(bytes, 240) == 0u);
    CHECK(load32(bytes, 248) == 0u);

    /* Now the other shape: the registry gate stopped a healthy start after
     * stage 10, which must be distinguishable from a stage-10 FAILURE. */
    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED;
    record.terminal_status = 0;
    record.flags = APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED;
    record.stage_gate_present = 1u;
    record.stage_gate_max_stage = (uint32_t)APPLE_AGX_GPU_STAGE_POWER_UP;
    record.gate_stopped_stage =
        (uint32_t)APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED;
    record.power_up_status = 0;
    memcpy(bytes, &record, sizeof(record));

    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED) != 0);
    CHECK(load32(bytes, 240) == 1u);
    CHECK(load32(bytes, 244) == 10u);
    CHECK(load32(bytes, 248) == 11u);
    /* terminal_status is SUCCESS: the gate is not a failure. */
    CHECK(load32(bytes, 44) == 0u);
    CHECK(load32(bytes, 76) == 0u);
}

/*
 * The v4 firmware-boot block.
 *
 * This is what makes the FIRST run that ever starts the ASC CPU bisectable.
 * `stage` cannot help: everything from ASC-start through the asynchronous
 * DeviceControl observation is stage 12, because the stage numbers are frozen
 * and there is no room between 12 and 13. These four fields sub-divide it, and
 * the point of the test is
 * that a GATED stop and a FAILED stop are told apart positionally, by hand,
 * from a hex dump.
 */
static void test_v4_firmware_step_block_is_decodable(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    /* Firmware step values are APPENDED, NEVER INSERTED, exactly like the
     * stage numbers. Pin every published one. */
    CHECK((int)APPLE_AGX_GPU_FW_STEP_NONE == 0);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_CALIBRATION_ACCEPTED == 1);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_ASC_STARTED == 2);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_KERNEL_UAT_READY == 3);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_RTKIT_PLATFORM_READY == 4);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_INITDATA_BUILT == 5);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_HEAP_RUNTIME_READY == 6);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED == 7);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_GFX_ENDPOINT_STARTED == 8);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_DOORBELL_ENDPOINT_STARTED == 9);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_INIT_SENT == 10);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_DEVCTRL_DOORBELL_SENT == 11);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_KICKFW_DOORBELL_SENT == 12);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED == 13);

    /* The step order must match AgxkmdFirmwareBoot()'s real order, because a
     * decoder reads "furthest reached" as a magnitude comparison. */
    CHECK((int)APPLE_AGX_GPU_FW_STEP_CALIBRATION_ACCEPTED <
          (int)APPLE_AGX_GPU_FW_STEP_ASC_STARTED);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_ASC_STARTED <
          (int)APPLE_AGX_GPU_FW_STEP_INITDATA_BUILT);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_INITDATA_BUILT <
          (int)APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED <
          (int)APPLE_AGX_GPU_FW_STEP_INIT_SENT);
    CHECK((int)APPLE_AGX_GPU_FW_STEP_INIT_SENT <
          (int)APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED);

    /* The flag bit is distinct from every other frozen bit. */
    CHECK(APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED == 0x00010000u);
    CHECK((APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED &
           APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED) == 0u);
    CHECK((APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED &
           APPLE_AGX_GPU_TELEMETRY_FLAG_START_SETTLED) == 0u);

    /*
     * Case 1: AgxMaxFirmwareStep=2 stopped the run right after ASC start.
     * This is a DELIBERATE stop -- the ASC was started and then quiesced, no
     * interrupt object was ever created, and the device still reached Started.
     */
    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED;
    record.flags = APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED |
                   APPLE_AGX_GPU_TELEMETRY_FLAG_FAIL_OPEN_TAKEN;
    record.firmware_step = (uint32_t)APPLE_AGX_GPU_FW_STEP_ASC_STARTED;
    record.firmware_step_gate_present = 1u;
    record.firmware_step_gate_max =
        (uint32_t)APPLE_AGX_GPU_FW_STEP_ASC_STARTED;
    record.firmware_gate_stopped_step =
        (uint32_t)APPLE_AGX_GPU_FW_STEP_KERNEL_UAT_READY;
    record.mailbox_interrupt_created = 0u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(load32(bytes, 264) == 2u);
    CHECK(load32(bytes, 268) == 1u);
    CHECK(load32(bytes, 272) == 2u);
    CHECK(load32(bytes, 276) == 3u);
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED) != 0);
    /*
     * The decisive pair: a capped run must NOT have created the mailbox
     * interrupt, because it deliberately quiesces before the complete boot
     * path transfers mailbox ownership to the driver.
     */
    CHECK(load32(bytes, 252) == 0u);
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED) == 0);
    /* A step gate is not a stage gate; the two must never be conflated. */
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED) == 0);
    CHECK(load32(bytes, 248) == 0u);

    /*
     * Case 2: no gate, and firmware boot FAILED on its own at RTKit boot.
     * gate_stopped_step stays 0 and the gated flag stays clear, so the stop
     * reads as a hardware verdict and firmware_status is meaningful.
     */
    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED;
    record.firmware_step =
        (uint32_t)APPLE_AGX_GPU_FW_STEP_HEAP_RUNTIME_READY;
    record.firmware_status = (int32_t)0xC00000B5; /* STATUS_IO_TIMEOUT */
    record.firmware_step_gate_present = 0u;
    record.firmware_step_gate_max = 0u;
    record.firmware_gate_stopped_step = 0u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(load32(bytes, 264) == 6u);
    CHECK(load32(bytes, 268) == 0u);
    CHECK(load32(bytes, 276) == 0u);
    CHECK((load32(bytes, 40) &
           APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED) == 0);
    /* The step that FOLLOWS the last completed one is what failed. */
    CHECK(load32(bytes, 264) + 1u ==
          (uint32_t)APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED);
    CHECK(load32(bytes, 84) == 0xC00000B5u);
}

/* The v5 snapshot is captured before fail-closed ownership cleanup. Its
 * purpose is to distinguish an unread command ring from bad UAT publication,
 * a stopped/crashed ASC, a live SGX fault, or an unrelated wait criterion. */
static void test_v5_firmware_diagnostics_are_decodable(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.devctrl_rptr = 0u;
    record.devctrl_wptr = 1u;
    record.initdata_root_dva = UINT64_C(0xffffffa000000000);
    record.devctrl_state_dva = UINT64_C(0xffffffa800000600);
    record.devctrl_ring_dva = UINT64_C(0xffffffa000072000);
    record.uat_ttb0 = UINT64_C(0x0000000800010001);
    record.uat_ttb1 = UINT64_C(0x0000000100000001);
    record.sgx_fault_info = UINT64_C(0x123456789abcdef1);
    record.rtkit_last_rx_payload = UINT64_C(0x0042000000000000);
    record.rtkit_last_tx_payload = UINT64_C(0x0083000000000010);
    record.devctrl_message0 = 0x1au;
    record.devctrl_poll_count = 4u;
    record.devctrl_service_rc = -22;
    record.devctrl_app_messages = 3u;
    record.rtkit_last_rx_endpoint = 0x20u;
    record.rtkit_last_tx_endpoint = 0x21u;
    record.asc_cpu_control = 0x10u;
    record.asc_cpu_status = 0x1u;  /* NTASI_ASC_CPU_STATUS_RUNNING */
    record.asc_a2i_control = 0x20000u; /* NTASI_ASC_MBOX_CONTROL_EMPTY */
    record.asc_i2a_control = 0x20000u;
    record.fw_status_halted = 1u;
    record.fw_status_resume = 2u;
    record.fw_status_unk40 = 3u;
    record.fw_status_unk_ctr = 4u;
    record.fw_status_halt_count = UINT64_C(0x1122334455667788);
    record.rtkit_messages_received = 9u;
    record.rtkit_messages_sent = 10u;
    record.rtkit_boot_step = 11u;
    record.rtkit_crashed = 1u;
    memcpy(bytes, &record, sizeof(record));

    CHECK(load32(bytes, 32) == 480u);
    CHECK(load32(bytes, 28) == 6u);
    CHECK(load32(bytes, 280) == 0u);
    CHECK(load32(bytes, 284) == 1u);
    CHECK(load64(bytes, 288) == UINT64_C(0xffffffa000000000));
    CHECK(load64(bytes, 296) == UINT64_C(0xffffffa800000600));
    CHECK(load64(bytes, 304) == UINT64_C(0xffffffa000072000));
    CHECK(load64(bytes, 312) == UINT64_C(0x0000000800010001));
    CHECK(load64(bytes, 320) == UINT64_C(0x0000000100000001));
    CHECK(load64(bytes, 328) == UINT64_C(0x123456789abcdef1));
    CHECK(load64(bytes, 336) == UINT64_C(0x0042000000000000));
    CHECK(load64(bytes, 344) == UINT64_C(0x0083000000000010));
    CHECK(load32(bytes, 352) == 0x1au);
    CHECK(load32(bytes, 356) == 4u);
    CHECK(load32(bytes, 360) == (uint32_t)-22);
    CHECK(load32(bytes, 364) == 3u);
    CHECK(load32(bytes, 368) == 0x20u);
    CHECK(load32(bytes, 372) == 0x21u);
    CHECK(load32(bytes, 376) == 0x10u);
    CHECK(load32(bytes, 380) == 0x1u);
    CHECK(load32(bytes, 384) == 0x20000u);
    CHECK(load32(bytes, 388) == 0x20000u);
    CHECK(load32(bytes, 392) == 1u);
    CHECK(load32(bytes, 396) == 2u);
    CHECK(load32(bytes, 400) == 3u);
    CHECK(load32(bytes, 404) == 4u);
    CHECK(load64(bytes, 408) == UINT64_C(0x1122334455667788));
    CHECK(load32(bytes, 416) == 9u);
    CHECK(load32(bytes, 420) == 10u);
    CHECK(load32(bytes, 424) == 11u);
    CHECK(load32(bytes, 428) == 1u);
}

static void test_v6_asc_release_boundary_is_decodable(void)
{
    struct apple_agx_gpu_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    record.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.asc_start_cpu_control_before = 0u;
    record.asc_start_cpu_status_before = 0x2au;
    record.asc_start_a2i_control_before = 0x00409d01u;
    record.asc_start_i2a_control_before = 0x00027701u;
    record.asc_start_cpu_control_after = 0x10u;
    record.asc_start_cpu_status_after = 0x28u;
    record.asc_start_a2i_control_after = 0x00409d01u;
    record.asc_start_i2a_control_after = 0x00027701u;
    record.asc_start_pmgr_gpx = 0x0f0000ffu;
    record.asc_start_pmgr_afr = 0x0f0402ffu;
    record.asc_start_pmgr_gfx = 0x0f0000ffu;
    memcpy(bytes, &record, sizeof(record));

    CHECK(load32(bytes, 32) == 480u);
    CHECK(load32(bytes, 28) == 6u);
    CHECK(load32(bytes, 432) == 0u);
    CHECK(load32(bytes, 436) == 0x2au);
    CHECK(load32(bytes, 440) == 0x00409d01u);
    CHECK(load32(bytes, 444) == 0x00027701u);
    CHECK(load32(bytes, 448) == 0x10u);
    CHECK(load32(bytes, 452) == 0x28u);
    CHECK(load32(bytes, 456) == 0x00409d01u);
    CHECK(load32(bytes, 460) == 0x00027701u);
    CHECK(load32(bytes, 464) == 0x0f0000ffu);
    CHECK(load32(bytes, 468) == 0x0f0402ffu);
    CHECK(load32(bytes, 472) == 0x0f0000ffu);
    CHECK(load32(bytes, 476) == 0u);
}

int main(void)
{
    test_abi_is_frozen();
    test_stage_numbering_is_append_only();
    test_flag_bits_are_frozen();
    test_record_round_trips_through_bytes();
    test_power_up_failure_is_nameable();
    test_passive_handling_verdict();
    test_v3_start_guard_block_is_decodable();
    test_v4_firmware_step_block_is_decodable();
    test_v5_firmware_diagnostics_are_decodable();
    test_v6_asc_release_boundary_is_decodable();

    if (failures != 0) {
        printf("apple-agx-gpu telemetry: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-agx-gpu telemetry: all checks passed\n");
    return 0;
}
