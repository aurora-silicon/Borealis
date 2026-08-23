/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

/*
 * Host tests for AppleNvme's REG_BINARY start-telemetry ABI
 * (AppleNvmeStartTelemetryV1, the desktop-readable channel).
 *
 * The header's _Static_asserts already make a layout change a build break.
 * What is checked here is what a _Static_assert cannot check: that the byte
 * image at each declared offset carries the field the offline decoder reads
 * there, and that the record can actually distinguish the failure modes it was
 * added to distinguish -- in particular the ones that all present as
 * "ACPI\NTAS2003 problem_status = 0xC0000001" today.
 *
 * The offsets are literals ON PURPOSE: a third independent copy alongside the
 * header assert and the layout JSON, because this project's recurring failure
 * is a single source of offsets that is quietly wrong.
 */

#include "../AppleNvmeTelemetry.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(_condition, _message)                                           \
    do {                                                                      \
        if (!(_condition)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, (_message));       \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static uint32_t
read_u32(const unsigned char *bytes, size_t offset)
{
    uint32_t value = 0;

    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

static uint64_t
read_u64(const unsigned char *bytes, size_t offset)
{
    uint64_t value = 0;

    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

static int32_t
read_i32(const unsigned char *bytes, size_t offset)
{
    int32_t value = 0;

    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

static void
test_abi_constants(void)
{
    CHECK(sizeof(struct apple_nvme_start_telemetry_v1) == 744u,
          "ANSR record must be 744 bytes at layout version 14");
    CHECK(APPLE_NVME_START_TELEMETRY_SIGNATURE == UINT32_C(0x52534e41),
          "signature must spell ANSR");
    CHECK(APPLE_NVME_START_TELEMETRY_VERSION == 14u, "version 14");
    /*
     * Each tail must begin exactly where the previous size ended, or a decoder
     * reading a mixed-age capture -- which is the normal case here, since the
     * target runs whatever .sys was last deployed -- silently shifts every
     * field. This is not hypothetical: the 2026-08-01 J414s capture was a
     * 192-byte v1 record decoded against a 264-byte header.
     */
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   rtkit_last_rx_payload) == 192u,
          "the v2 block must start at the old 192-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   asc_cpu_status) == 264u,
          "the v3 block must start at the old 264-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   asc_aperture_physical) == 312u,
          "the v4 block must start at the old 312-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_page_physical) == 384u,
          "the v5 block must start at the old 384-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   asc_cpu_control_before_release) == 416u,
          "the v6 block must start at the old 416-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_ans2_word_at_gate_entry) == 448u,
          "the v7 block must start at the old 448-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_ans2_power_on_status) == 464u,
          "the v8 block must start at the old 464-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_ans2_gate_va) == 472u,
          "the v9 block must start at the old 472-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_ans2_after_release_va) == 496u,
          "the v10 block must start at the old 496-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   rtkit_stale_first_payload) == 552u,
          "the v11 block must start at the old 552-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_preflight_before) == 648u,
          "the v12 block must start at the old 648-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   pmgr_gate_blocked_mmio) == 704u,
          "the v13 block must start at the old 704-byte size");
    CHECK(offsetof(struct apple_nvme_start_telemetry_v1,
                   asc_base_va) == 712u,
          "the v14 block must start at the old 712-byte size");
    CHECK(APPLE_NVME_START_TELEMETRY_LIVE == UINT32_C(0x4556494c),
          "success marker must spell LIVE");
    CHECK(APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS == 4u,
          "the record carries exactly four PMGR domains");
    /*
     * The framing magic of the StorPort records must NOT collide with this
     * record's signature: ABG diagnostics scans one input
     * for both, and a collision would make it decode one as the other.
     */
    CHECK(APPLE_NVME_START_TELEMETRY_SIGNATURE != APPLE_NVME_TELEMETRY_MAGIC,
          "the two channels must not share a magic");
}

static void
test_fields_round_trip_at_declared_offsets(void)
{
    struct apple_nvme_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.pmgr_power_physical[0] = UINT64_C(0x000000028e080000);
    record.pmgr_power_physical[1] = UINT64_C(0x000000028e080008);
    record.pmgr_power_physical[2] = UINT64_C(0x000000028e080010);
    record.pmgr_power_physical[3] = UINT64_C(0x000000028e080018);
    record.namespace_block_count = UINT64_C(0x000000003a386030);
    record.dma_pool_physical = UINT64_C(0x0000000900000000);
    record.signature = APPLE_NVME_START_TELEMETRY_SIGNATURE;
    record.version = APPLE_NVME_START_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = 7; /* AppleNvmeStartAscInit */
    record.flags = APPLE_NVME_START_FLAG_PMGR_DOMAINS_ACTIVE |
                   APPLE_NVME_START_FLAG_READ_ONLY_REQUIRED;
    record.start_status = -42;
    record.find_adapter_result = 1; /* SP_RETURN_FOUND, storport.h:10647 */
    record.access_range_count = 3;
    record.access_ranges_required = 3;
    record.profile = 3; /* AppleNvmeProfileModernSart3 */
    record.start_attempts = 2;
    record.success_marker = 0;
    record.sart_used_entries = 0;
    record.sart_protected_entries = 0;
    record.asc_cpu_control = 0x00000010u;
    record.asc_a2i_control = 0x00020001u;
    record.asc_i2a_control = 0x00020002u;
    record.rtkit_flags = 1;
    record.rtkit_iop_power = 0x00000020u;
    record.rtkit_ap_power = 0x00000020u;
    record.nvme_cc = 0x00460001u;
    record.nvme_csts = 0x00000001u;
    record.nvme_boot_status = 0xde71ce55u;
    record.controller_flags = 3;
    record.last_substage = 11;
    record.failure_operation = 3;
    record.failure_register = 0x0000001cu;
    record.failure_observed = 0x00000000u;
    record.failure_expected = 0x00000001u;
    record.pmgr_power_values[0] = 0x0f0000ffu;
    record.pmgr_power_values[1] = 0x0f0004ffu;
    record.pmgr_power_values[2] = 0x0f0000ffu;
    record.pmgr_power_values[3] = 0x0f0000ffu;
    record.publish_status = 0;
    record.publish_target = (uint32_t)AppleNvmeTelemetryTargetDriverKey;
    record.publish_count = 2;
    record.rtkit_last_rx_payload = UINT64_C(0x0010000b000c000d);
    record.rtkit_last_tx_payload = UINT64_C(0x0060000000000220);
    record.rtkit_last_rx_endpoint = 0;
    record.rtkit_last_tx_endpoint = 0;
    record.rtkit_system_endpoints = 0x0000011eu;
    record.rtkit_boot_step = 3; /* NTASI_RTKIT_BOOT_STEP_WAIT_HELLO */
    record.rtkit_poll_attempts = 2000000u;
    record.rtkit_epmap_rounds = 0;
    record.rtkit_messages_received = 0;
    record.rtkit_messages_sent = 1;
    record.rtkit_hello_version = 0x000c000bu;
    record.rtkit_optional_endpoints_failed = 0x00000400u;
    record.asc_cpu_control_entry = 0x00000000u;
    record.asc_i2a_control_entry = 0x00020001u;
    record.nvme_boot_status_entry = 0xde71ce55u;
    record.sart_entry_counts_entry = 0x00000000u;
    record.asc_cpu_status = 0x00000002u;       /* STOPPED, not RUNNING */
    record.asc_cpu_status_entry = 0x00000002u;
    record.asc_a2i_control_entry = 0x00020001u;
    record.pmgr_ans2_reset_status = 0;
    record.pmgr_ans2_word_before = 0x0f0004ffu;
    record.pmgr_ans2_word_after = 0x0f0004ffu;
    record.rtkit_boot_attempts = 1;
    record.rtkit_boot_path = (uint32_t)AppleNvmeRtkitPathColdReset;
    record.rtkit_first_status = 0;
    record.rtkit_first_boot_step = 0;
    record.rtkit_ap_power_acked = 0;
    record.rtkit_unexpected_mgmt = 0;
    record.asc_aperture_physical = UINT64_C(0x347400000);
    record.nvme_aperture_physical = UINT64_C(0x34bcc0000);
    record.sart_aperture_physical = UINT64_C(0x34bc50000);
    record.ans2_derived_physical = UINT64_C(0x2902801a8);
    record.asc_aperture_expected = UINT64_C(0x347400000);
    record.asc_aperture_length = 0x8840u;
    record.nvme_aperture_length = 0x28124u;
    record.sart_aperture_length = 0xc0u;
    record.ans2_derive_status = (uint32_t)AppleNvmeAns2DeriveOkFallback;
    record.ans2_map_storport_null = 1;
    record.ans2_map_fallback_null = 0;
    record.pmgr_word_usable = 3;
    record.access_range_memory_mask = 0x7u;
    record.pmgr_page_physical = UINT64_C(0x290280000);
    record.pmgr_ans2_word_settled = 0x0f0000ffu;
    record.pmgr_ans2_word_at_boot = 0x0f0000ffu;
    record.pmgr_ans2_settle_polls = 0;
    record.pmgr_ans2_settle_status = 0;
    record.pmgr_ans2_va_offset = 0x1a8u;
    record.pmgr_derive_flags = APPLE_NVME_PMGR_DERIVE_PAGE_MAPPED |
                               APPLE_NVME_PMGR_DERIVE_MAPPED_BY_MM |
                               APPLE_NVME_PMGR_DERIVE_ALL_DOMAINS |
                               APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK;
    record.asc_cpu_control_before_release = 0x00000000u;
    record.asc_cpu_control_written = 0x00000010u;
    record.asc_cpu_control_readback = 0x00000010u;
    record.asc_cpu_status_before_release = 0x0000000au;
    record.asc_cpu_status_after_release = 0x00000008u;
    record.asc_cpu_status_first_change = 0x00000008u;
    record.asc_cpu_status_change_polls = 0;
    record.asc_release_flags = APPLE_NVME_RELEASE_FLAG_SETTLE_RAN |
                               APPLE_NVME_RELEASE_FLAG_START_EXCLUSIVE |
                               APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK |
                               APPLE_NVME_RELEASE_FLAG_GATE_RAN;
    record.pmgr_ans2_word_at_gate_entry = 0x0f00003fu;
    record.pmgr_ans2_word_after_boot = 0x0f0000ffu;
    record.pmgr_ans2_release_gate_polls = 37;
    record.pmgr_ans2_release_gate_status = 0;
    record.pmgr_ans2_power_on_status = 1; /* ALREADY_ACTIVE */
    record.pmgr_ans2_gate_va = UINT64_C(0xffffc000a01801a8);
    record.pmgr_ans2_sweep_va = UINT64_C(0xffffc000a01801a8);
    record.pmgr_ans2_gate_extracted = 0x0f0fu; /* ACTUAL 0xf, TARGET 0xf */
    record.pmgr_ans2_sweep_word = 0x0f0000ffu;
    record.pmgr_ans2_after_release_va = UINT64_C(0xffffc000a01801a8);
    record.pmgr_ans2_after_release_word = 0x0f0000ffu;
    record.pmgr_ans2_after_release_extracted = 0x0f0fu;
    record.asc_cpu_status_trace[0] = 0x00000028u;
    record.asc_cpu_status_trace[1] = 0x00000008u;
    record.asc_cpu_status_trace_polls[0] = 3u;
    record.asc_cpu_status_trace_polls[1] = 417u;
    record.asc_cpu_status_transitions = 2u;
    memcpy(bytes, &record, sizeof(bytes));

    CHECK(read_u64(bytes, 0) == record.pmgr_power_physical[0],
          "pmgr_power_physical[0] at 0");
    CHECK(read_u64(bytes, 8) == record.pmgr_power_physical[1],
          "pmgr_power_physical[1] at 8");
    CHECK(read_u64(bytes, 16) == record.pmgr_power_physical[2],
          "pmgr_power_physical[2] at 16");
    CHECK(read_u64(bytes, 24) == record.pmgr_power_physical[3],
          "pmgr_power_physical[3] at 24");
    CHECK(read_u64(bytes, 32) == record.namespace_block_count,
          "namespace_block_count at 32");
    CHECK(read_u64(bytes, 40) == record.dma_pool_physical,
          "dma_pool_physical at 40");
    CHECK(read_u32(bytes, 48) == APPLE_NVME_START_TELEMETRY_SIGNATURE,
          "signature at 48");
    CHECK(read_u32(bytes, 52) == 14u, "version at 52");
    CHECK(read_u32(bytes, 56) == 744u, "size at 56");
    CHECK(read_u32(bytes, 60) == 7u, "stage at 60");
    CHECK(read_u32(bytes, 64) == record.flags, "flags at 64");
    CHECK(read_i32(bytes, 68) == -42, "start_status at 68");
    CHECK(read_i32(bytes, 72) == 1, "find_adapter_result at 72");
    CHECK(read_u32(bytes, 76) == 3u, "access_range_count at 76");
    CHECK(read_u32(bytes, 80) == 3u, "access_ranges_required at 80");
    CHECK(read_u32(bytes, 84) == 3u, "profile at 84");
    CHECK(read_u32(bytes, 88) == 2u, "start_attempts at 88");
    CHECK(read_u32(bytes, 92) == 0u, "success_marker at 92");
    CHECK(read_u32(bytes, 96) == 0u, "sart_used_entries at 96");
    CHECK(read_u32(bytes, 100) == 0u, "sart_protected_entries at 100");
    CHECK(read_u32(bytes, 104) == 0x00000010u, "asc_cpu_control at 104");
    CHECK(read_u32(bytes, 108) == 0x00020001u, "asc_a2i_control at 108");
    CHECK(read_u32(bytes, 112) == 0x00020002u, "asc_i2a_control at 112");
    CHECK(read_u32(bytes, 116) == 1u, "rtkit_flags at 116");
    CHECK(read_u32(bytes, 120) == 0x00000020u, "rtkit_iop_power at 120");
    CHECK(read_u32(bytes, 124) == 0x00000020u, "rtkit_ap_power at 124");
    CHECK(read_u32(bytes, 128) == 0x00460001u, "nvme_cc at 128");
    CHECK(read_u32(bytes, 132) == 0x00000001u, "nvme_csts at 132");
    CHECK(read_u32(bytes, 136) == 0xde71ce55u, "nvme_boot_status at 136");
    CHECK(read_u32(bytes, 140) == 3u, "controller_flags at 140");
    CHECK(read_u32(bytes, 144) == 11u, "last_substage at 144");
    CHECK(read_u32(bytes, 148) == 3u, "failure_operation at 148");
    CHECK(read_u32(bytes, 152) == 0x0000001cu, "failure_register at 152");
    CHECK(read_u32(bytes, 156) == 0x00000000u, "failure_observed at 156");
    CHECK(read_u32(bytes, 160) == 0x00000001u, "failure_expected at 160");
    CHECK(read_u32(bytes, 164) == 0x0f0000ffu, "pmgr_power_values[0] at 164");
    CHECK(read_u32(bytes, 168) == 0x0f0004ffu, "pmgr_power_values[1] at 168");
    CHECK(read_u32(bytes, 172) == 0x0f0000ffu, "pmgr_power_values[2] at 172");
    CHECK(read_u32(bytes, 176) == 0x0f0000ffu, "pmgr_power_values[3] at 176");
    CHECK(read_i32(bytes, 180) == 0, "publish_status at 180");
    CHECK(read_u32(bytes, 184) == 1u, "publish_target at 184");
    CHECK(read_u32(bytes, 188) == 2u, "publish_count at 188");
    /* Version 2. */
    CHECK(read_u64(bytes, 192) == UINT64_C(0x0010000b000c000d),
          "rtkit_last_rx_payload at 192");
    CHECK(read_u64(bytes, 200) == UINT64_C(0x0060000000000220),
          "rtkit_last_tx_payload at 200");
    CHECK(read_u32(bytes, 208) == 0u, "rtkit_last_rx_endpoint at 208");
    CHECK(read_u32(bytes, 212) == 0u, "rtkit_last_tx_endpoint at 212");
    CHECK(read_u32(bytes, 216) == 0x0000011eu,
          "rtkit_system_endpoints at 216");
    CHECK(read_u32(bytes, 220) == 3u, "rtkit_boot_step at 220");
    CHECK(read_u32(bytes, 224) == 2000000u, "rtkit_poll_attempts at 224");
    CHECK(read_u32(bytes, 228) == 0u, "rtkit_epmap_rounds at 228");
    CHECK(read_u32(bytes, 232) == 0u, "rtkit_messages_received at 232");
    CHECK(read_u32(bytes, 236) == 1u, "rtkit_messages_sent at 236");
    CHECK(read_u32(bytes, 240) == 0x000c000bu, "rtkit_hello_version at 240");
    CHECK(read_u32(bytes, 244) == 0x00000400u,
          "rtkit_optional_endpoints_failed at 244");
    CHECK(read_u32(bytes, 248) == 0u, "asc_cpu_control_entry at 248");
    CHECK(read_u32(bytes, 252) == 0x00020001u, "asc_i2a_control_entry at 252");
    CHECK(read_u32(bytes, 256) == 0xde71ce55u,
          "nvme_boot_status_entry at 256");
    CHECK(read_u32(bytes, 260) == 0u, "sart_entry_counts_entry at 260");
    /* Version 3. */
    CHECK(read_u32(bytes, 264) == 0x00000002u, "asc_cpu_status at 264");
    CHECK(read_u32(bytes, 268) == 0x00000002u, "asc_cpu_status_entry at 268");
    CHECK(read_u32(bytes, 272) == 0x00020001u, "asc_a2i_control_entry at 272");
    CHECK(read_i32(bytes, 276) == 0, "pmgr_ans2_reset_status at 276");
    CHECK(read_u32(bytes, 280) == 0x0f0004ffu, "pmgr_ans2_word_before at 280");
    CHECK(read_u32(bytes, 284) == 0x0f0004ffu, "pmgr_ans2_word_after at 284");
    CHECK(read_u32(bytes, 288) == 1u, "rtkit_boot_attempts at 288");
    CHECK(read_u32(bytes, 292) == 2u, "rtkit_boot_path at 292");
    CHECK(read_i32(bytes, 296) == 0, "rtkit_first_status at 296");
    CHECK(read_u32(bytes, 300) == 0u, "rtkit_first_boot_step at 300");
    CHECK(read_u32(bytes, 304) == 0u, "rtkit_ap_power_acked at 304");
    CHECK(read_u32(bytes, 308) == 0u, "rtkit_unexpected_mgmt at 308");
    /* Version 4. */
    CHECK(read_u64(bytes, 312) == UINT64_C(0x347400000),
          "asc_aperture_physical at 312");
    CHECK(read_u64(bytes, 320) == UINT64_C(0x34bcc0000),
          "nvme_aperture_physical at 320");
    CHECK(read_u64(bytes, 328) == UINT64_C(0x34bc50000),
          "sart_aperture_physical at 328");
    CHECK(read_u64(bytes, 336) == UINT64_C(0x2902801a8),
          "ans2_derived_physical at 336");
    CHECK(read_u64(bytes, 344) == UINT64_C(0x347400000),
          "asc_aperture_expected at 344");
    CHECK(read_u32(bytes, 352) == 0x8840u, "asc_aperture_length at 352");
    CHECK(read_u32(bytes, 356) == 0x28124u, "nvme_aperture_length at 356");
    CHECK(read_u32(bytes, 360) == 0xc0u, "sart_aperture_length at 360");
    CHECK(read_u32(bytes, 364) == 6u, "ans2_derive_status at 364");
    CHECK(read_u32(bytes, 368) == 1u, "ans2_map_storport_null at 368");
    CHECK(read_u32(bytes, 372) == 0u, "ans2_map_fallback_null at 372");
    CHECK(read_u32(bytes, 376) == 3u, "pmgr_word_usable at 376");
    CHECK(read_u32(bytes, 380) == 7u, "access_range_memory_mask at 380");
    /* Version 5. */
    CHECK(read_u64(bytes, 384) == UINT64_C(0x290280000),
          "pmgr_page_physical at 384");
    CHECK(read_u32(bytes, 392) == 0x0f0000ffu,
          "pmgr_ans2_word_settled at 392");
    CHECK(read_u32(bytes, 396) == 0x0f0000ffu,
          "pmgr_ans2_word_at_boot at 396");
    CHECK(read_u32(bytes, 400) == 0u, "pmgr_ans2_settle_polls at 400");
    CHECK(read_i32(bytes, 404) == 0, "pmgr_ans2_settle_status at 404");
    CHECK(read_u32(bytes, 408) == 0x1a8u, "pmgr_ans2_va_offset at 408");
    CHECK(read_u32(bytes, 412) == 0xfu, "pmgr_derive_flags at 412");
    /* Version 6. */
    CHECK(read_u32(bytes, 416) == 0u, "asc_cpu_control_before_release at 416");
    CHECK(read_u32(bytes, 420) == 0x10u, "asc_cpu_control_written at 420");
    CHECK(read_u32(bytes, 424) == 0x10u, "asc_cpu_control_readback at 424");
    CHECK(read_u32(bytes, 428) == 0x0au,
          "asc_cpu_status_before_release at 428");
    CHECK(read_u32(bytes, 432) == 0x08u,
          "asc_cpu_status_after_release at 432");
    CHECK(read_u32(bytes, 436) == 0x08u,
          "asc_cpu_status_first_change at 436");
    CHECK(read_u32(bytes, 440) == 0u, "asc_cpu_status_change_polls at 440");
    CHECK(read_u32(bytes, 444) == 0x17u, "asc_release_flags at 444");
    /* Version 7. */
    CHECK(read_u32(bytes, 448) == 0x0f00003fu,
          "pmgr_ans2_word_at_gate_entry at 448");
    CHECK(read_u32(bytes, 452) == 0x0f0000ffu,
          "pmgr_ans2_word_after_boot at 452");
    CHECK(read_u32(bytes, 456) == 37u,
          "pmgr_ans2_release_gate_polls at 456");
    CHECK(read_i32(bytes, 460) == 0, "pmgr_ans2_release_gate_status at 460");
    /* Version 8. */
    CHECK(read_i32(bytes, 464) == 1, "pmgr_ans2_power_on_status at 464");
    CHECK(read_u32(bytes, 468) == 0u, "reserved_v8 at 468");
    /* Version 9. */
    CHECK(read_u64(bytes, 472) == UINT64_C(0xffffc000a01801a8),
          "pmgr_ans2_gate_va at 472");
    CHECK(read_u64(bytes, 480) == UINT64_C(0xffffc000a01801a8),
          "pmgr_ans2_sweep_va at 480");
    CHECK(read_u32(bytes, 488) == 0x0f0fu,
          "pmgr_ans2_gate_extracted at 488");
    CHECK(read_u32(bytes, 492) == 0x0f0000ffu,
          "pmgr_ans2_sweep_word at 492");
    /* Version 10. */
    CHECK(read_u64(bytes, 496) == UINT64_C(0xffffc000a01801a8),
          "pmgr_ans2_after_release_va at 496");
    CHECK(read_u32(bytes, 504) == 0x0f0000ffu,
          "pmgr_ans2_after_release_word at 504");
    CHECK(read_u32(bytes, 508) == 0x0f0fu,
          "pmgr_ans2_after_release_extracted at 508");
    CHECK(read_u32(bytes, 512) == 0x00000028u, "asc_cpu_status_trace[0] at 512");
    CHECK(read_u32(bytes, 516) == 0x00000008u, "asc_cpu_status_trace[1] at 516");
    CHECK(read_u32(bytes, 528) == 3u, "asc_cpu_status_trace_polls[0] at 528");
    CHECK(read_u32(bytes, 532) == 417u, "asc_cpu_status_trace_polls[1] at 532");
    CHECK(read_u32(bytes, 544) == 2u, "asc_cpu_status_transitions at 544");
    CHECK(read_u32(bytes, 548) == 0u, "reserved_v10 at 548");
}

/*
 * THE ONE THE v6 TAIL WAS ADDED FOR.
 *
 * With the ps_ans2 domain ACTIVE, the mapping proven at offset 0x1a8, the
 * reset converged and bring-up on path 2, a coprocessor that never answers has
 * three remaining explanations that a single post-mortem CPU_STATUS sample
 * cannot separate: the CPU_CONTROL write never took, the core never fetched an
 * instruction, or it ran briefly and stopped.  Each needs a different next
 * move, so each must read differently.
 */
static void
test_the_three_reasons_a_released_core_stays_silent_are_separable(void)
{
    struct apple_nvme_start_telemetry_v1 write_lost;
    struct apple_nvme_start_telemetry_v1 inert;
    struct apple_nvme_start_telemetry_v1 ran_then_died;

    /* 1. The write did not stick: readback disagrees with what we wrote. */
    memset(&write_lost, 0, sizeof(write_lost));
    write_lost.asc_cpu_control_written = 0x00000010u;
    write_lost.asc_cpu_control_readback = 0x00000000u;
    write_lost.asc_release_flags = APPLE_NVME_RELEASE_FLAG_SETTLE_RAN;

    /* 2. The write took and the core never moved for the whole watch. */
    memset(&inert, 0, sizeof(inert));
    inert.asc_cpu_control_written = 0x00000010u;
    inert.asc_cpu_control_readback = 0x00000010u;
    inert.asc_cpu_status_before_release = 0x0000000au; /* STOPPED */
    inert.asc_cpu_status_after_release = 0x00000008u;  /* neither */
    inert.asc_cpu_status_first_change = 0x00000008u;
    inert.asc_cpu_status_change_polls = 0;
    inert.asc_release_flags = APPLE_NVME_RELEASE_FLAG_SETTLE_RAN |
                              APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK;

    /* 3. The core moved -- it executed at least briefly. */
    memset(&ran_then_died, 0, sizeof(ran_then_died));
    ran_then_died.asc_cpu_control_written = 0x00000010u;
    ran_then_died.asc_cpu_control_readback = 0x00000010u;
    ran_then_died.asc_cpu_status_after_release = 0x00000008u;
    ran_then_died.asc_cpu_status_first_change = 0x00000001u; /* RUNNING */
    ran_then_died.asc_cpu_status_change_polls = 12;
    ran_then_died.asc_release_flags =
        APPLE_NVME_RELEASE_FLAG_SETTLE_RAN |
        APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK |
        APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED;

    CHECK((write_lost.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK) == 0,
          "a lost CPU_CONTROL write is stated, not inferred from silence");
    CHECK(write_lost.asc_cpu_control_readback !=
              write_lost.asc_cpu_control_written,
          "and both sides of the comparison are published");
    CHECK((inert.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK) != 0 &&
              (inert.asc_release_flags &
               APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED) == 0,
          "an inert core has a good readback and a status that never moved");
    CHECK(inert.asc_cpu_status_change_polls == 0,
          "zero change polls is what 'never moved' looks like");
    CHECK((ran_then_died.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED) != 0 &&
              ran_then_died.asc_cpu_status_change_polls != 0,
          "a core that executed is separable from one that never did");
    CHECK((ran_then_died.asc_cpu_status_first_change & 0x1u) != 0,
          "and the state it reached is recorded, not just that it changed");

    /* The three must not collide on any single field. */
    CHECK(write_lost.asc_release_flags != inert.asc_release_flags &&
              inert.asc_release_flags != ran_then_died.asc_release_flags &&
              write_lost.asc_release_flags != ran_then_died.asc_release_flags,
          "the three explanations must never share a flags word");

    /*
     * SETTLE_RAN exists because a settle reporting 0 polls is CORRECT when
     * PS_ACTUAL already equals PS_TARGET, and identical to one never reached.
     */
    CHECK((inert.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_SETTLE_RAN) != 0,
          "a settle that executed says so, so a 0-poll settle is readable");
    CHECK(APPLE_NVME_RELEASE_FLAG_SETTLE_RAN !=
              APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED,
          "and it is its own bit, not shared with the release watch");
}

/*
 * THE ONE THE v4 TAIL WAS ADDED FOR.
 *
 * The v3 build shipped the ps_ans2 derivation and the machine reported
 * pmgr_ans2_reset_status = -1000, "never attempted": the fix was present and
 * inert, and the record could not say which of four gates refused.  Those four
 * have nothing in common -- a profile mismatch is a driver-binding problem, a
 * SoC-fingerprint mismatch is a firmware _CRS change, and a mapping refusal is
 * a StorPort API constraint -- so a status that collapses them costs a boot
 * every time.  This is the same defect as the three indistinguishable -22
 * sites and it gets the same treatment.
 */
static void
test_every_derivation_gate_names_itself(void)
{
    struct apple_nvme_start_telemetry_v1 records[5];
    size_t index;
    size_t other;

    memset(records, 0, sizeof(records));
    /* Not SARTv3 at all. */
    records[0].ans2_derive_status = (uint32_t)AppleNvmeAns2DeriveWrongProfile;
    records[0].profile = 2;
    /* SARTv3, but firmware published the words, so nothing was derived. */
    records[1].ans2_derive_status = (uint32_t)AppleNvmeAns2DeriveUsedCrs;
    records[1].profile = 3;
    records[1].flags = APPLE_NVME_START_FLAG_PMGR_RESOURCES_PRESENT;
    /* SARTv3, no _CRS words, but the ASC aperture is not this SoC's. */
    records[2].ans2_derive_status = (uint32_t)AppleNvmeAns2DeriveWrongSoc;
    records[2].profile = 3;
    records[2].asc_aperture_physical = UINT64_C(0x38f400000); /* T600x */
    records[2].asc_aperture_expected = UINT64_C(0x347400000);
    /* Right SoC, right profile, and both mappers refused. */
    records[3].ans2_derive_status = (uint32_t)AppleNvmeAns2DeriveMapRefused;
    records[3].profile = 3;
    records[3].asc_aperture_physical = UINT64_C(0x347400000);
    records[3].asc_aperture_expected = UINT64_C(0x347400000);
    records[3].ans2_derived_physical = UINT64_C(0x2902801a8);
    records[3].ans2_map_storport_null = 1;
    records[3].ans2_map_fallback_null = 1;
    /* StorPort refused; the MmMapIoSpace fallback carried it. */
    records[4].ans2_derive_status = (uint32_t)AppleNvmeAns2DeriveOkFallback;
    records[4].profile = 3;
    records[4].ans2_map_storport_null = 1;
    records[4].ans2_map_fallback_null = 0;
    records[4].flags = APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED;

    /* Every gate is a distinct value -- that is the whole property. */
    for (index = 0; index < 5; ++index)
        for (other = index + 1; other < 5; ++other)
            CHECK(records[index].ans2_derive_status !=
                      records[other].ans2_derive_status,
                  "each derivation gate must have its own status");
    /* And none of them is the "never evaluated" zero, so a zeroed record and
     * a record that reached the gate are still separable. */
    for (index = 0; index < 5; ++index)
        CHECK(records[index].ans2_derive_status !=
                  (uint32_t)AppleNvmeAns2DeriveNotEvaluated,
              "a gate that ran must not report not-evaluated");

    /* The two mapping outcomes are separable from each other AND from a
     * refusal, which is what the untested StorPort assumption needed. */
    CHECK(records[3].ans2_map_storport_null == 1 &&
              records[3].ans2_map_fallback_null == 1,
          "a total refusal records BOTH mappers failing");
    CHECK(records[4].ans2_map_storport_null == 1 &&
              records[4].ans2_map_fallback_null == 0,
          "a fallback success records StorPort failing and MmMapIoSpace not");
    CHECK(AppleNvmeAns2DeriveOkStorPort != AppleNvmeAns2DeriveOkFallback,
          "which mapper won must be visible: it decides whether the unmap is "
          "StorPortFreeDeviceBase or MmUnmapIoSpace");

    /* The SoC gate publishes both sides of the comparison it made. */
    CHECK(records[2].asc_aperture_physical != records[2].asc_aperture_expected,
          "a wrong-soc record carries the mismatch, not just the verdict");
    CHECK(records[3].asc_aperture_physical == records[3].asc_aperture_expected,
          "and a map-refusal record shows the fingerprint DID match, so the "
          "two failures can never be confused");
}

/*
 * CPU_STATUS has three meaningful states, not two, and the third is the one
 * that mattered.  Measured on J414s with the v3 build: entry 0x0a
 * (STOPPED|FIQ_NOT_PEND), failure 0x08 (FIQ_NOT_PEND only).  STOPPED cleared
 * and RUNNING never set -- the run bit was ACCEPTED by the hardware and the
 * core still did not start, which rules out "the write did not land" and
 * "the mailbox is wrong" in one reading.
 */
static void
test_cpu_status_separates_accepted_from_started(void)
{
    struct apple_nvme_start_telemetry_v1 measured;
    struct apple_nvme_start_telemetry_v1 never_released;
    struct apple_nvme_start_telemetry_v1 started;

    memset(&measured, 0, sizeof(measured));
    measured.asc_cpu_status_entry = 0x0au; /* STOPPED | FIQ_NOT_PEND */
    measured.asc_cpu_status = 0x08u;       /* FIQ_NOT_PEND only */

    memset(&never_released, 0, sizeof(never_released));
    never_released.asc_cpu_status_entry = 0x0au;
    never_released.asc_cpu_status = 0x0au; /* still STOPPED */

    memset(&started, 0, sizeof(started));
    started.asc_cpu_status_entry = 0x0au;
    started.asc_cpu_status = 0x01u;        /* RUNNING */

    CHECK((measured.asc_cpu_status & 0x1u) == 0 &&
              (measured.asc_cpu_status & 0x2u) == 0,
          "the measured failure is neither RUNNING nor STOPPED");
    CHECK((never_released.asc_cpu_status & 0x2u) != 0,
          "a run bit that never took leaves STOPPED set");
    CHECK((started.asc_cpu_status & 0x1u) != 0,
          "a core that started reports RUNNING");
    CHECK(measured.asc_cpu_status != never_released.asc_cpu_status &&
              measured.asc_cpu_status != started.asc_cpu_status,
          "'accepted but never started' is its own state and must not decode "
          "as either of the other two");
    CHECK((measured.asc_cpu_status_entry & 0x2u) != 0,
          "and the entry sample proves the core was STOPPED when inherited, "
          "so the transition is this driver's doing");
}

/*
 * THE ONE THE v3 TAIL WAS ADDED FOR.
 *
 * A stage-12 timeout has exactly two physical shapes, and v2 could not tell
 * them apart because the only run-state field it carried -- asc_cpu_control --
 * reads 0x10 in BOTH: the driver writes that bit itself before it waits.
 *
 *   Never ran:  CPU_STATUS has RUNNING clear, and the A2I mailbox still holds
 *               the INIT message we queued (FIFOCNT != 0 with RPTR unmoved).
 *               That is a core that was released but never reset -- fixed by
 *               performing the ps_ans2 reset (apple.c:1103-1113).
 *   Ran, mute:  CPU_STATUS has RUNNING set and the IOP drained the FIFO. The
 *               reset is not the problem; the mailbox or firmware is.
 *
 * The measured J414s A2I word was 0x00100101, which decodes (m1n1
 * proxyclient/m1n1/hw/asc.py:5-12) as ENABLE=1, WPTR=1, RPTR=0, FIFOCNT=1 --
 * one message written by us and never read.
 */
static void
test_the_two_shapes_of_a_hello_timeout_are_distinguishable(void)
{
    struct apple_nvme_start_telemetry_v1 never_ran;
    struct apple_nvme_start_telemetry_v1 ran_but_mute;

    memset(&never_ran, 0, sizeof(never_ran));
    never_ran.stage = 12;
    never_ran.start_status = -22;
    never_ran.rtkit_boot_step = 3; /* WAIT_HELLO */
    never_ran.asc_cpu_control = 0x00000010u; /* the driver wrote this */
    never_ran.asc_cpu_status = 0x00000002u;  /* STOPPED, RUNNING clear */
    never_ran.asc_a2i_control = 0x00100101u; /* FIFOCNT 1, WPTR 1, RPTR 0 */
    never_ran.asc_i2a_control = 0x00020001u; /* EMPTY, never written */
    never_ran.rtkit_boot_path = (uint32_t)AppleNvmeRtkitPathColdNoReset;

    memset(&ran_but_mute, 0, sizeof(ran_but_mute));
    ran_but_mute.stage = 12;
    ran_but_mute.start_status = -22;
    ran_but_mute.rtkit_boot_step = 3;
    ran_but_mute.asc_cpu_control = 0x00000010u;
    ran_but_mute.asc_cpu_status = 0x00000001u;  /* RUNNING */
    ran_but_mute.asc_a2i_control = 0x00021101u; /* drained: RPTR == WPTR */
    ran_but_mute.asc_i2a_control = 0x00020001u;
    ran_but_mute.rtkit_boot_path = (uint32_t)AppleNvmeRtkitPathColdReset;

    CHECK(never_ran.asc_cpu_control == ran_but_mute.asc_cpu_control,
          "the run-bit REQUEST is identical in both, by construction -- which "
          "is why v2 could not separate them");
    CHECK((never_ran.asc_cpu_status & 0x1u) !=
              (ran_but_mute.asc_cpu_status & 0x1u),
          "CPU_STATUS.RUNNING is the answer CPU_CONTROL cannot give");
    CHECK(((never_ran.asc_a2i_control >> 20) & 0xfu) != 0 &&
              ((never_ran.asc_a2i_control >> 12) & 0xfu) == 0,
          "a non-empty A2I FIFO with RPTR still at 0 means the IOP never read "
          "the message this driver queued");
    CHECK(((ran_but_mute.asc_a2i_control >> 12) & 0xfu) ==
              ((ran_but_mute.asc_a2i_control >> 8) & 0xfu),
          "RPTR == WPTR means the IOP drained the FIFO, so it executed");
    CHECK(never_ran.rtkit_boot_path != ran_but_mute.rtkit_boot_path,
          "and the record names which bring-up shape produced each");
    CHECK(AppleNvmeRtkitPathColdNoReset != AppleNvmeRtkitPathColdReset,
          "'halted with no reset available' is the known-bad shape and must "
          "never decode as an ordinary cold boot");
}

/*
 * The reset is the fix, so "was it attempted, and did it converge" has to be
 * readable without a debugger. A missing reset and a failed reset are
 * different problems -- one is a resource-mapping gap, the other is hardware.
 */
static void
test_the_ans2_reset_trace_is_unambiguous(void)
{
    struct apple_nvme_start_telemetry_v1 not_attempted;
    struct apple_nvme_start_telemetry_v1 attempted_failed;
    struct apple_nvme_start_telemetry_v1 attempted_ok;

    memset(&not_attempted, 0, sizeof(not_attempted));
    not_attempted.pmgr_ans2_reset_status = APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED;

    memset(&attempted_failed, 0, sizeof(attempted_failed));
    attempted_failed.flags = APPLE_NVME_START_FLAG_ANS2_RESET_PERFORMED |
                             APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED;
    attempted_failed.pmgr_ans2_reset_status = -2; /* ERR_NOT_ACTIVE */
    attempted_failed.pmgr_ans2_word_before = 0x00000000u;

    memset(&attempted_ok, 0, sizeof(attempted_ok));
    attempted_ok.flags = APPLE_NVME_START_FLAG_ANS2_RESET_PERFORMED |
                         APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED;
    attempted_ok.pmgr_ans2_reset_status = 0;
    attempted_ok.pmgr_ans2_word_before = 0x0f0004ffu;
    attempted_ok.pmgr_ans2_word_after = 0x0f0004ffu;

    CHECK((not_attempted.flags &
           APPLE_NVME_START_FLAG_ANS2_RESET_PERFORMED) == 0,
          "a record with no reset says so with a flag, not with a zero status "
          "that also means success");
    CHECK(not_attempted.pmgr_ans2_reset_status !=
              attempted_ok.pmgr_ans2_reset_status,
          "NOT_ATTEMPTED must not collide with RESET_OK (0)");
    CHECK(APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED < -7,
          "NOT_ATTEMPTED must sit outside enum ntasi_ans_pmgr_reset_status's "
          "range (0, -1..-7)");
    CHECK(attempted_failed.pmgr_ans2_reset_status != 0 &&
              attempted_ok.pmgr_ans2_reset_status == 0,
          "a reset that ran and refused is separable from one that converged");
    CHECK((attempted_ok.flags & APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED) != 0,
          "and the record says the word was derived rather than mapped from "
          "_CRS, so a firmware change is visible in the capture");
}

/*
 * THE ONE THE RECORD WAS EXTENDED FOR.
 *
 * ntasi_rtkit_runtime_boot() returns NTASI_RTKIT_RUNTIME_ERR_TIMEOUT (-22)
 * from three unrelated waits, and every one of them leaves iop_power and
 * ap_power at the POWER_OFF the function assigned on entry. A v1 record of
 * all three is byte-identical in every field it carries, which is exactly what
 * happened on J414s/T6020: "stage 12, status -22, iop 0, ap 0" was consistent
 * with a coprocessor that never spoke, one that spoke and stopped, and one
 * that completed the handshake and refused to power on.
 */
static void
test_the_three_timeout_sites_are_distinguishable(void)
{
    struct apple_nvme_start_telemetry_v1 dead;
    struct apple_nvme_start_telemetry_v1 went_silent;
    struct apple_nvme_start_telemetry_v1 no_power_ack;

    memset(&dead, 0, sizeof(dead));
    dead.stage = 12;             /* AppleNvmeStartRtkitBoot */
    dead.start_status = -22;     /* NTASI_RTKIT_RUNTIME_ERR_TIMEOUT */
    dead.rtkit_boot_step = 3;    /* WAIT_HELLO */
    dead.rtkit_messages_sent = 1;
    dead.rtkit_messages_received = 0;
    dead.rtkit_system_endpoints = 0;

    memset(&went_silent, 0, sizeof(went_silent));
    went_silent.stage = 12;
    went_silent.start_status = -22;
    went_silent.rtkit_boot_step = 5; /* WAIT_EPMAP */
    went_silent.rtkit_messages_sent = 2;
    went_silent.rtkit_messages_received = 1;
    went_silent.rtkit_hello_version = 0x000c000bu;
    went_silent.rtkit_system_endpoints = 0;

    memset(&no_power_ack, 0, sizeof(no_power_ack));
    no_power_ack.stage = 12;
    no_power_ack.start_status = -22;
    no_power_ack.rtkit_boot_step = 8; /* WAIT_IOP_POWER */
    no_power_ack.rtkit_system_endpoints = 0x0000011eu;
    no_power_ack.rtkit_messages_received = 3;

    /* The v1 fields alone cannot tell them apart -- that is the defect. */
    CHECK(dead.start_status == went_silent.start_status &&
              dead.start_status == no_power_ack.start_status,
          "all three report the same core status, by construction");
    CHECK(dead.rtkit_iop_power == went_silent.rtkit_iop_power &&
              dead.rtkit_iop_power == no_power_ack.rtkit_iop_power,
          "all three leave iop_power at POWER_OFF, by construction");
    /* The v2 fields must. */
    CHECK(dead.rtkit_boot_step != went_silent.rtkit_boot_step &&
              went_silent.rtkit_boot_step != no_power_ack.rtkit_boot_step,
          "the boot step names which wait timed out");
    CHECK(dead.rtkit_messages_received == 0 &&
              went_silent.rtkit_messages_received != 0,
          "'never said a word' is separable from 'spoke and stopped'");
    CHECK(dead.rtkit_hello_version == 0 && went_silent.rtkit_hello_version != 0,
          "a parsed HELLO proves the firmware executed at least that far");
    CHECK(no_power_ack.rtkit_system_endpoints != 0,
          "a non-zero endpoint map proves the whole handshake completed");
}

/*
 * asc_cpu_control reads 0x10 at EVERY RTKit-boot failure, because
 * ntasi_rtkit_runtime_boot() sets the START bit itself before waiting. Read
 * without the entry snapshot it looks like evidence that the coprocessor was
 * running, when it is only evidence that this driver asked it to. The same
 * applies to nvme_boot_status: NTASI_ANS_BOOT_STATUS_OK is a completely
 * different fact depending on whether it was already there.
 */
static void
test_inherited_state_is_separable_from_what_the_driver_did(void)
{
    struct apple_nvme_start_telemetry_v1 handed_over_halted;
    struct apple_nvme_start_telemetry_v1 handed_over_running;

    memset(&handed_over_halted, 0, sizeof(handed_over_halted));
    handed_over_halted.asc_cpu_control = 0x00000010u; /* we set it */
    handed_over_halted.asc_cpu_control_entry = 0x00000000u;
    handed_over_halted.nvme_boot_status = 0xde71ce55u;
    handed_over_halted.nvme_boot_status_entry = 0xde71ce55u;
    handed_over_halted.flags = APPLE_NVME_START_FLAG_ENTRY_SAMPLED |
                               APPLE_NVME_START_FLAG_ANS_BOOT_STATUS_PRESET |
                               APPLE_NVME_START_FLAG_SART_EMPTY_AT_INIT;

    memset(&handed_over_running, 0, sizeof(handed_over_running));
    handed_over_running.asc_cpu_control = 0x00000010u;
    handed_over_running.asc_cpu_control_entry = 0x00000010u;
    handed_over_running.flags = APPLE_NVME_START_FLAG_ENTRY_SAMPLED |
                                APPLE_NVME_START_FLAG_ASC_WAS_RUNNING;

    CHECK(handed_over_halted.asc_cpu_control ==
              handed_over_running.asc_cpu_control,
          "the failure-time run bit is identical in both, by construction");
    CHECK(handed_over_halted.asc_cpu_control_entry !=
              handed_over_running.asc_cpu_control_entry,
          "only the entry snapshot says who set it");
    CHECK((handed_over_halted.flags &
           APPLE_NVME_START_FLAG_ANS_BOOT_STATUS_PRESET) != 0,
          "a BOOT_STATUS that was already OK is marked as inherited");
    CHECK((handed_over_halted.flags &
           APPLE_NVME_START_FLAG_SART_EMPTY_AT_INIT) != 0,
          "an empty SART allow-list is stated explicitly, not inferred from a "
          "zero count that could also mean 'never read'");
    /* A zero entry field with no ENTRY_SAMPLED is 'never read', not 'zero'. */
    CHECK((APPLE_NVME_START_FLAG_ENTRY_SAMPLED &
           APPLE_NVME_START_FLAG_MMIO_READ) == 0,
          "the entry snapshot needs its own presence bit");
}

/*
 * 0xC0000182 (SP_RETURN_BAD_CONFIG out of HwFindAdapter) and 0xC0000001
 * (HwPassiveInitialize returning FALSE) are the two states this devnode has
 * actually been in, and they are the two the record must never conflate.
 */
static void
test_find_adapter_and_bringup_failures_are_distinguishable(void)
{
    struct apple_nvme_start_telemetry_v1 bad_config;
    struct apple_nvme_start_telemetry_v1 bringup;

    memset(&bad_config, 0, sizeof(bad_config));
    bad_config.find_adapter_result = 3; /* SP_RETURN_BAD_CONFIG */
    bad_config.access_range_count = 3;
    bad_config.access_ranges_required = 7;

    memset(&bringup, 0, sizeof(bringup));
    bringup.find_adapter_result = 1; /* SP_RETURN_FOUND */
    bringup.flags = APPLE_NVME_START_FLAG_PASSIVE_INIT_ENTERED;
    bringup.stage = 11; /* AppleNvmeStartRtkitInit */
    bringup.start_status = -7;

    CHECK(bad_config.find_adapter_result != 1,
          "a _CRS refusal is visible in find_adapter_result alone");
    CHECK((bad_config.flags & APPLE_NVME_START_FLAG_PASSIVE_INIT_ENTERED) == 0,
          "a _CRS refusal never entered passive init");
    CHECK(bringup.find_adapter_result == 1 &&
              (bringup.flags & APPLE_NVME_START_FLAG_PASSIVE_INIT_ENTERED) != 0,
          "a bring-up refusal passed HwFindAdapter and entered passive init");
    CHECK(bringup.stage != bad_config.stage,
          "the bring-up failure names a stage the _CRS failure cannot");
}

/*
 * "The register read as zero" and "the PMGR gate forbade the read" are the
 * same bytes without an explicit flag -- and on this SoC the second case is
 * the one where a load would have stalled the fabric forever. Conflating them
 * would turn a refusal-to-read into a false hardware reading.
 */
static void
test_unread_mmio_is_not_reported_as_zero(void)
{
    struct apple_nvme_start_telemetry_v1 gated;
    struct apple_nvme_start_telemetry_v1 measured;

    memset(&gated, 0, sizeof(gated));
    gated.nvme_csts = 0;
    gated.flags = 0; /* MMIO_READ absent */

    memset(&measured, 0, sizeof(measured));
    measured.nvme_csts = 0;
    measured.flags = APPLE_NVME_START_FLAG_MMIO_READ;

    CHECK(gated.nvme_csts == measured.nvme_csts,
          "the two are byte-identical in the value field, as expected");
    CHECK((gated.flags & APPLE_NVME_START_FLAG_MMIO_READ) !=
              (measured.flags & APPLE_NVME_START_FLAG_MMIO_READ),
          "only the MMIO_READ flag separates a real zero from an unread one");
}

/*
 * The read-only build policy must be legible from the record. This driver must
 * never write the internal SSD -- it holds macOS -- so a record that cannot
 * show the policy was in force is a record that cannot prove it.
 */
static void
test_read_only_policy_is_recorded(void)
{
    struct apple_nvme_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    record.flags = APPLE_NVME_START_FLAG_READ_ONLY_REQUIRED |
                   APPLE_NVME_START_FLAG_READ_ONLY_ACTIVE;

    CHECK((record.flags & APPLE_NVME_START_FLAG_READ_ONLY_REQUIRED) != 0,
          "the build-time policy is recorded");
    CHECK((record.flags & APPLE_NVME_START_FLAG_READ_ONLY_ACTIVE) != 0,
          "the runtime policy is recorded separately");
    CHECK(APPLE_NVME_START_FLAG_READ_ONLY_REQUIRED !=
              APPLE_NVME_START_FLAG_READ_ONLY_ACTIVE,
          "a build that requires it and a runtime that applied it are "
          "different questions and need different bits");
}

/*
 * The record must say WHERE it landed. A fallback that could not be told from
 * the primary would make "the driver key was unreachable" invisible -- and the
 * driver key is the whole point, since device-key telemetry has been silently
 * lost in this repository before.
 */
static void
test_publish_target_distinguishes_the_fallback(void)
{
    CHECK(AppleNvmeTelemetryTargetNone == 0,
          "a zeroed record must read as never-written");
    CHECK(AppleNvmeTelemetryTargetDriverKey !=
              AppleNvmeTelemetryTargetServiceKey,
          "driver key and service key must be distinguishable");
    CHECK(AppleNvmeTelemetryTargetDriverKey != AppleNvmeTelemetryTargetNone,
          "a successful driver-key write must not read as never-written");
}

/*
 * THE ONE THE v5 TAIL WAS ADDED FOR.
 *
 * The v4 hardware run reported pmgr_ans2_reset_status = 0 (converged) next to
 * a power-state word of 0x0F00003F, which decodes as PS_TARGET 0xf /
 * PS_ACTUAL 0x3.  Those two cannot both be true of the same register:
 * ntasi_ans_pmgr_reset_assert() returns ERR_NOT_ACTIVE unless PS_ACTUAL is
 * ACTIVE, and ntasi_ans_pmgr_reset_deassert()'s final wait carries
 * NTASI_ANS_PMGR_ACTUAL_MASK with ACTUAL_ACTIVE expected.  The record must be
 * able to express the difference between "the domain would not come up" and
 * "we were not addressing the domain we thought", because the fixes are
 * opposite: one is a power-sequencing problem, the other is a pointer bug that
 * was resetting an unrelated domain.
 */
static void
test_a_wrong_intra_page_offset_is_distinguishable_from_a_dead_domain(void)
{
    struct apple_nvme_start_telemetry_v1 wrong_pointer;
    struct apple_nvme_start_telemetry_v1 dead_domain;
    struct apple_nvme_start_telemetry_v1 healthy;

    /* The pointer lost the 0x1a8 offset: reads and writes hit 0x290280000. */
    memset(&wrong_pointer, 0, sizeof(wrong_pointer));
    wrong_pointer.pmgr_page_physical = UINT64_C(0x290280000);
    wrong_pointer.pmgr_ans2_va_offset = 0;
    wrong_pointer.pmgr_derive_flags = APPLE_NVME_PMGR_DERIVE_PAGE_MAPPED |
                                      APPLE_NVME_PMGR_DERIVE_ALL_DOMAINS;
    wrong_pointer.pmgr_ans2_reset_status = 0;

    /* The pointer is right and the domain genuinely will not settle. */
    memset(&dead_domain, 0, sizeof(dead_domain));
    dead_domain.pmgr_page_physical = UINT64_C(0x290280000);
    dead_domain.pmgr_ans2_va_offset = 0x1a8u; /* NTASI_ANS_PMGR_OFFSET_ANS2 */
    dead_domain.pmgr_derive_flags = APPLE_NVME_PMGR_DERIVE_PAGE_MAPPED |
                                    APPLE_NVME_PMGR_DERIVE_ALL_DOMAINS |
                                    APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK;
    dead_domain.pmgr_ans2_word_settled = 0x0f00003fu; /* ACTUAL 3, TARGET f */
    dead_domain.pmgr_ans2_word_at_boot = 0x0f00003fu;
    dead_domain.pmgr_ans2_settle_polls = 10000u;
    dead_domain.pmgr_ans2_settle_status = -21; /* POWER_ERR_TIMEOUT */

    memset(&healthy, 0, sizeof(healthy));
    healthy.pmgr_ans2_va_offset = 0x1a8u; /* NTASI_ANS_PMGR_OFFSET_ANS2 */
    healthy.pmgr_derive_flags = APPLE_NVME_PMGR_DERIVE_PAGE_MAPPED |
                                APPLE_NVME_PMGR_DERIVE_ALL_DOMAINS |
                                APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK;
    healthy.pmgr_ans2_word_settled = 0x0f0000ffu; /* ACTUAL f, TARGET f */
    healthy.pmgr_ans2_word_at_boot = 0x0f0000ffu;
    healthy.pmgr_ans2_settle_polls = 0;

    CHECK((wrong_pointer.pmgr_derive_flags &
           APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK) == 0,
          "a pointer that lost the intra-page offset says so with a flag");
    CHECK((dead_domain.pmgr_derive_flags &
           APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK) != 0,
          "a correct pointer says so too, so the two cannot be confused");
    CHECK(wrong_pointer.pmgr_ans2_va_offset !=
              dead_domain.pmgr_ans2_va_offset,
          "and the raw offset is published, not just the verdict");
    CHECK(dead_domain.pmgr_ans2_va_offset == 0x1a8u,
          "the correct ps_ans2 intra-page offset is 0x1a8");

    /* Settle evidence separates 'never moved' from 'moved and stalled'. */
    CHECK(healthy.pmgr_ans2_settle_polls == 0 &&
              healthy.pmgr_ans2_settle_status == 0,
          "a domain already at target settles in zero polls");
    CHECK(dead_domain.pmgr_ans2_settle_polls != 0 &&
              dead_domain.pmgr_ans2_settle_status != 0,
          "a domain that never reaches target spends its whole budget");
    CHECK(((healthy.pmgr_ans2_word_at_boot >> 4) & 0xfu) ==
              (healthy.pmgr_ans2_word_at_boot & 0xfu),
          "PS_ACTUAL == PS_TARGET is what 'settled' means");
    CHECK(((dead_domain.pmgr_ans2_word_at_boot >> 4) & 0xfu) !=
              (dead_domain.pmgr_ans2_word_at_boot & 0xfu),
          "and the failing case is visibly not that");
    /* 0x3 is not a state either reference defines. */
    CHECK(((dead_domain.pmgr_ans2_word_at_boot >> 4) & 0xfu) != 0x0u &&
              ((dead_domain.pmgr_ans2_word_at_boot >> 4) & 0xfu) != 0x4u &&
              ((dead_domain.pmgr_ans2_word_at_boot >> 4) & 0xfu) != 0xfu,
          "the observed PS_ACTUAL is none of PWRGATE/CLKGATE/ACTIVE, which is "
          "itself evidence and must survive into the record verbatim");
}

/*
 * THE genpd BARRIER, which is what the line-by-line review found.
 *
 * Linux's ANS2 domain is a generic_pm_domain whose ->power_on is
 * apple_pmgr_ps_set(genpd, PS_ACTIVE, auto_enable=true)
 * (pmdomain/apple/pmgr-pwrstate.c:143-146 -> 56-127): it writes
 * PS_TARGET=ACTIVE, BLOCKS on PS_ACTUAL==ACTIVE for 100 us, then sets
 * AUTO_ENABLE -- all before the consumer driver's probe is entered.  Our
 * derived path skipped it, because the four-domain sequence is gated on
 * PmgrResourcesPresent which is FALSE whenever the words were derived.
 * "Ran and was already active" and "never ran" must not be the same record.
 */
static void
test_the_power_on_barrier_is_distinguishable_from_never_running(void)
{
    struct apple_nvme_start_telemetry_v1 skipped;
    struct apple_nvme_start_telemetry_v1 already;
    struct apple_nvme_start_telemetry_v1 driven;

    memset(&skipped, 0, sizeof(skipped));
    skipped.pmgr_ans2_power_on_status = APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED;

    memset(&already, 0, sizeof(already));
    already.asc_release_flags = APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN;
    already.pmgr_ans2_power_on_status = 1; /* POWER_OK_ALREADY_ACTIVE */

    memset(&driven, 0, sizeof(driven));
    driven.asc_release_flags = APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN;
    driven.pmgr_ans2_power_on_status = 0; /* POWER_OK */

    CHECK((skipped.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN) == 0,
          "a barrier that never ran says so with a flag");
    CHECK((already.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN) != 0 &&
              (driven.asc_release_flags &
               APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN) != 0,
          "and one that ran does too, either outcome");
    CHECK(already.pmgr_ans2_power_on_status !=
              driven.pmgr_ans2_power_on_status,
          "'already steady-ACTIVE, nothing written' is separable from 'we "
          "drove it to ACTIVE' -- the second means iBoot did NOT leave it on");
    CHECK(skipped.pmgr_ans2_power_on_status !=
              driven.pmgr_ans2_power_on_status &&
              skipped.pmgr_ans2_power_on_status !=
              already.pmgr_ans2_power_on_status,
          "and NOT_ATTEMPTED collides with neither");
    CHECK(APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN !=
              APPLE_NVME_RELEASE_FLAG_GATE_RAN,
          "the power-on barrier and the release gate are different steps at "
          "different moments and must never share a bit");
}

/*
 * THE ONE THE v9 TAIL WAS ADDED FOR.
 *
 * The v8 record reported every pmgr_ans2_word_* field as 0x0F00003F and the
 * four-domain sweep as 0x0F0000FF at nominally the same address, inside one
 * start, with a gate that claimed zero polls and success on the first value --
 * which its own arithmetic cannot produce.  Address, timing and extraction are
 * three different bugs with three different fixes, and the record has to name
 * which one rather than leaving it to cross-field inference.
 */
static void
test_pointer_timing_and_extraction_faults_are_separable(void)
{
    struct apple_nvme_start_telemetry_v1 wrong_pointer;
    struct apple_nvme_start_telemetry_v1 bad_extraction;
    struct apple_nvme_start_telemetry_v1 pure_timing;

    memset(&wrong_pointer, 0, sizeof(wrong_pointer));
    wrong_pointer.pmgr_ans2_gate_va = UINT64_C(0xffffc000a0180000);
    wrong_pointer.pmgr_ans2_sweep_va = UINT64_C(0xffffc000a01801a8);

    /* Same VA, but the gate compared fields the stored word does not carry. */
    memset(&bad_extraction, 0, sizeof(bad_extraction));
    bad_extraction.pmgr_ans2_gate_va = UINT64_C(0xffffc000a01801a8);
    bad_extraction.pmgr_ans2_sweep_va = UINT64_C(0xffffc000a01801a8);
    bad_extraction.pmgr_ans2_word_at_gate_entry = 0x0f00003fu; /* 3 / f */
    bad_extraction.pmgr_ans2_gate_extracted = 0x0f0fu;         /* f / f */

    /* Same VA, honest extraction, and the words still differ: that is time. */
    memset(&pure_timing, 0, sizeof(pure_timing));
    pure_timing.pmgr_ans2_gate_va = UINT64_C(0xffffc000a01801a8);
    pure_timing.pmgr_ans2_sweep_va = UINT64_C(0xffffc000a01801a8);
    pure_timing.pmgr_ans2_word_at_gate_entry = 0x0f00003fu;
    pure_timing.pmgr_ans2_gate_extracted = 0x030fu;            /* 3 / f */
    pure_timing.pmgr_ans2_sweep_word = 0x0f0000ffu;

    CHECK(wrong_pointer.pmgr_ans2_gate_va != wrong_pointer.pmgr_ans2_sweep_va,
          "two readers using different VAs is stated outright");
    CHECK(bad_extraction.pmgr_ans2_gate_va ==
              bad_extraction.pmgr_ans2_sweep_va,
          "an extraction fault has matching VAs, so it cannot read as a "
          "pointer fault");
    CHECK(((bad_extraction.pmgr_ans2_gate_extracted >> 8) & 0xffu) !=
              ((bad_extraction.pmgr_ans2_word_at_gate_entry >> 4) & 0xfu),
          "and the gate's own extraction disagrees with the word it stored, "
          "which is the signature of a reporting bug rather than hardware");
    CHECK(((pure_timing.pmgr_ans2_gate_extracted >> 8) & 0xffu) ==
              ((pure_timing.pmgr_ans2_word_at_gate_entry >> 4) & 0xfu),
          "an honest extraction matches the word it came from");
    CHECK(pure_timing.pmgr_ans2_sweep_word !=
              pure_timing.pmgr_ans2_word_at_gate_entry,
          "leaving a genuine difference between two moments");
    /* The gate packs PS_ACTUAL in [15:8] and PS_TARGET in [7:0]. */
    CHECK((pure_timing.pmgr_ans2_gate_extracted & 0xffu) ==
              (pure_timing.pmgr_ans2_word_at_gate_entry & 0xfu),
          "PS_TARGET occupies the low byte of the packed extraction");
}

/*
 * THE ONE THE v10 TAIL WAS ADDED FOR.
 *
 * pmgr_ans2_word_at_boot reported PS_ACTUAL 3 on three consecutive hardware
 * runs while the gate's extraction from the SAME read at the SAME VA reported
 * 0xF/0xF with its self-consistency flag set.  Rather than keep arguing with
 * that field, the after-release sample supersedes it -- and it answers a
 * question the old field could not, because it is taken AFTER the CPU_CONTROL
 * write rather than before.  The two outcomes have opposite implications and
 * must never be confusable.
 */
static void
test_the_after_release_sample_separates_perturbation_from_a_lying_field(void)
{
    struct apple_nvme_start_telemetry_v1 perturbed;
    struct apple_nvme_start_telemetry_v1 stable;
    struct apple_nvme_start_telemetry_v1 not_sampled;

    /* Same VA either side of the write, and the domain LEAVES active. */
    memset(&perturbed, 0, sizeof(perturbed));
    perturbed.pmgr_ans2_gate_va = UINT64_C(0xffffc000a01801a8);
    perturbed.pmgr_ans2_after_release_va = UINT64_C(0xffffc000a01801a8);
    perturbed.pmgr_ans2_gate_extracted = 0x0f0fu;          /* f / f */
    perturbed.pmgr_ans2_after_release_extracted = 0x030fu; /* 3 / f */
    perturbed.pmgr_ans2_after_release_word = 0x0f00003fu;
    perturbed.asc_release_flags =
        APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED |
        APPLE_NVME_RELEASE_FLAG_WORD_SELF_CONSISTENT;

    /* Same VA, identical either side: the release is innocent. */
    memset(&stable, 0, sizeof(stable));
    stable.pmgr_ans2_gate_va = UINT64_C(0xffffc000a01801a8);
    stable.pmgr_ans2_after_release_va = UINT64_C(0xffffc000a01801a8);
    stable.pmgr_ans2_gate_extracted = 0x0f0fu;
    stable.pmgr_ans2_after_release_extracted = 0x0f0fu;
    stable.pmgr_ans2_after_release_word = 0x0f0000ffu;
    /* ...and the superseded field still disagrees with both. */
    stable.pmgr_ans2_word_at_boot = 0x0f00003fu;
    stable.asc_release_flags =
        APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED |
        APPLE_NVME_RELEASE_FLAG_WORD_SELF_CONSISTENT;

    memset(&not_sampled, 0, sizeof(not_sampled));
    not_sampled.asc_release_flags = APPLE_NVME_RELEASE_FLAG_WORD_SELF_CONSISTENT;

    CHECK((not_sampled.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED) == 0,
          "a sample that was never taken says so with a flag, so a zeroed "
          "word cannot read as 'the domain was off'");
    CHECK((perturbed.asc_release_flags &
           APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED) != 0 &&
              (stable.asc_release_flags &
               APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED) != 0,
          "and both real outcomes are flagged as sampled");
    CHECK(perturbed.pmgr_ans2_gate_va ==
              perturbed.pmgr_ans2_after_release_va &&
              stable.pmgr_ans2_gate_va == stable.pmgr_ans2_after_release_va,
          "both readings publish their VA so 'same address' is measured");
    CHECK(perturbed.pmgr_ans2_after_release_extracted !=
              perturbed.pmgr_ans2_gate_extracted,
          "a release that perturbs the domain shows different extractions "
          "either side of the write");
    CHECK(stable.pmgr_ans2_after_release_extracted ==
              stable.pmgr_ans2_gate_extracted,
          "a release that does not shows identical ones");
    CHECK(perturbed.pmgr_ans2_after_release_extracted !=
              stable.pmgr_ans2_after_release_extracted,
          "and the two conclusions can never be confused");
    /* In the stable case the superseded field contradicts a corroborated
     * reading at the same address, which is what condemns it. */
    CHECK(((stable.pmgr_ans2_word_at_boot >> 4) & 0xfu) !=
              ((stable.pmgr_ans2_after_release_extracted >> 8) & 0xffu),
          "pmgr_ans2_word_at_boot disagreeing with a corroborated same-VA "
          "reading is representable, which is what condemns the field");
    /* The extraction packs PS_ACTUAL in [15:8] and PS_TARGET in [7:0], the
     * same layout the gate uses, so the two are directly comparable. */
    CHECK((perturbed.pmgr_ans2_after_release_extracted & 0xffu) == 0x0fu,
          "PS_TARGET occupies the low byte of the after-release extraction");
    CHECK(((perturbed.pmgr_ans2_after_release_extracted >> 8) & 0xffu) == 0x03u,
          "and PS_ACTUAL the next byte, matching pmgr_ans2_gate_extracted");
}

/*
 * The CPU_STATUS watch used to stop at the first transition -- always the
 * STOPPED bit clearing at the release -- so it never saw the IDLE bit (bit 5,
 * m1n1 asc.py:17-22) clear later.  The measured 0x2A -> 0x28 -> 0x08 sequence
 * had its second step entirely unattributed.
 */
static void
test_the_status_trajectory_records_more_than_the_first_step(void)
{
    struct apple_nvme_start_telemetry_v1 inert;
    struct apple_nvme_start_telemetry_v1 moving;

    memset(&inert, 0, sizeof(inert));
    inert.asc_cpu_status_after_release = 0x00000028u;
    inert.asc_cpu_status_transitions = 0;

    memset(&moving, 0, sizeof(moving));
    moving.asc_cpu_status_after_release = 0x00000028u; /* IDLE|FIQ_NOT_PEND */
    moving.asc_cpu_status_trace[0] = 0x00000008u;      /* IDLE cleared */
    moving.asc_cpu_status_trace_polls[0] = 417u;
    moving.asc_cpu_status_transitions = 1;

    CHECK(inert.asc_cpu_status_transitions == 0,
          "a core that never moves again reports zero transitions");
    CHECK(moving.asc_cpu_status_transitions != 0,
          "and one that does is separable from it");
    CHECK(moving.asc_cpu_status_trace_polls[0] != 0,
          "the poll index says WHEN, which the old first-change-only watch "
          "could never report for anything past the release itself");
    /* IDLE is bit 5: 0x28 has it set, 0x08 does not. That transition is the
     * one the old watch structurally could not see. */
    CHECK((moving.asc_cpu_status_after_release & 0x20u) != 0 &&
              (moving.asc_cpu_status_trace[0] & 0x20u) == 0,
          "the IDLE bit clearing is recorded as its own step");
    CHECK((moving.asc_cpu_status_trace[0] & 0x1u) == 0,
          "and the core still never reaches RUNNING");
}

/*
 * THE GATE MUST BE ABLE TO SAY IT DID NOTHING.
 *
 * A successful start and a start where the leaf gate never existed produce
 * identical bytes everywhere else in this record.  pmgr_gate_blocked_mmio is
 * the field that separates them, and pmgr_gate_first_blocked names the
 * register that would have aborted the machine -- which for the 2026-08-01
 * `ans-live` measurement is SART + 0x10, i.e. block 4 offset 0x10, the load
 * that produced ESR 0x92000010 / FAR 0x34bc50010.
 */
static void
test_the_mmio_gate_reports_whether_it_had_to_act(void)
{
    struct apple_nvme_start_telemetry_v1 clean;
    struct apple_nvme_start_telemetry_v1 blocked;
    unsigned char bytes[sizeof(clean)];

    memset(&clean, 0, sizeof(clean));
    clean.pmgr_preflight_status = 1; /* AppleNvmePmgrPreflightOk */
    clean.pmgr_gate_blocked_mmio = 0;

    memset(&blocked, 0, sizeof(blocked));
    blocked.pmgr_preflight_status = 4; /* AppleNvmePmgrPreflightNotActive */
    blocked.pmgr_gate_blocked_mmio = 1;
    blocked.pmgr_gate_first_blocked = UINT32_C(0x04000010);

    CHECK(clean.pmgr_gate_blocked_mmio != blocked.pmgr_gate_blocked_mmio,
          "a start where nothing was refused is distinguishable from one "
          "where the gate stopped a load");
    CHECK((blocked.pmgr_gate_first_blocked >> 24) == 4u,
          "the refused block decodes to SART");
    CHECK((blocked.pmgr_gate_first_blocked & UINT32_C(0x00ffffff)) == 0x10u,
          "and to the exact offset that took the external abort");

    memcpy(bytes, &blocked, sizeof(blocked));
    CHECK(read_u32(bytes, 704) == 1u, "pmgr_gate_blocked_mmio at 704");
    CHECK(read_u32(bytes, 708) == UINT32_C(0x04000010),
          "pmgr_gate_first_blocked at 708");

    /*
     * The fail-closed status must not collide with any ntasi_ans_* code, or a
     * decoder would read "no PMGR word could be mapped" as a power-on timeout.
     */
    CHECK(APPLE_NVME_PMGR_STATUS_NO_WORDS == INT32_C(-1010),
          "the no-words refusal has its own start_status");
    CHECK(APPLE_NVME_PMGR_STATUS_NO_WORDS !=
              APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED,
          "and it is not the never-attempted marker");
}

/*
 * "THE DOMAIN WAS OFF" AND "THE POINTER WAS NEVER A VA" MUST NOT BE THE SAME
 * RECORD.
 *
 * 2026-08-02, `ans-live` reproduced cold: FAR 0x34bc50010 is the SART's
 * PHYSICAL base + 0x10, which read alone is equally consistent with a
 * physical address dereferenced as a pointer.  It was settled from an EL2
 * register dump -- the faulting register held a kernel VA, and a DIFFERENT
 * one on each boot -- but a record that needs a register dump to interpret is
 * a record that will be misread.  These fields decide it offline.
 */
static void
test_a_dead_domain_is_separable_from_a_bad_pointer(void)
{
    struct apple_nvme_start_telemetry_v1 powered_off;
    struct apple_nvme_start_telemetry_v1 bad_pointer;
    unsigned char bytes[sizeof(powered_off)];
    const uint32_t all_checks =
        APPLE_NVME_APERTURE_ASC_MAPPED | APPLE_NVME_APERTURE_NVME_MAPPED |
        APPLE_NVME_APERTURE_SART_MAPPED | APPLE_NVME_APERTURE_ASC_KERNEL_VA |
        APPLE_NVME_APERTURE_NVME_KERNEL_VA |
        APPLE_NVME_APERTURE_SART_KERNEL_VA |
        APPLE_NVME_APERTURE_SART_PAGE_OFFSET_OK |
        APPLE_NVME_APERTURE_ACCEPTED;

    /* The measured shape: a real mapping onto a domain that will not answer. */
    memset(&powered_off, 0, sizeof(powered_off));
    powered_off.sart_aperture_physical = UINT64_C(0x000000034bc50000);
    powered_off.sart_base_va = UINT64_C(0xffffdd07f75ef000);
    powered_off.aperture_map_flags = all_checks;
    powered_off.find_adapter_result = 0;

    /* The hypothesis that had to be excluded: the PA used as the pointer. */
    memset(&bad_pointer, 0, sizeof(bad_pointer));
    bad_pointer.sart_aperture_physical = UINT64_C(0x000000034bc50000);
    bad_pointer.sart_base_va = UINT64_C(0x000000034bc50000);
    bad_pointer.aperture_map_flags =
        APPLE_NVME_APERTURE_ASC_MAPPED | APPLE_NVME_APERTURE_NVME_MAPPED |
        APPLE_NVME_APERTURE_SART_MAPPED |
        APPLE_NVME_APERTURE_SART_PAGE_OFFSET_OK;
    bad_pointer.find_adapter_result = APPLE_NVME_APERTURE_STATUS_NOT_A_VA;

    CHECK(powered_off.sart_base_va != powered_off.sart_aperture_physical,
          "a real mapping never equals the physical address");
    CHECK(bad_pointer.sart_base_va == bad_pointer.sart_aperture_physical,
          "and the excluded hypothesis is exactly the case where it does");
    CHECK((powered_off.sart_base_va >> 63) == 1u,
          "a kernel VA has bit 63 set");
    CHECK((bad_pointer.sart_base_va >> 63) == 0u,
          "and a physical address on this SoC does not");
    CHECK((powered_off.aperture_map_flags &
           APPLE_NVME_APERTURE_ACCEPTED) != 0,
          "the measured shape passed every mapping check, so the fault is "
          "the bus, not the pointer");
    CHECK((bad_pointer.aperture_map_flags &
           APPLE_NVME_APERTURE_ACCEPTED) == 0,
          "the bad-pointer shape is refused before any dereference");
    CHECK(bad_pointer.find_adapter_result ==
              APPLE_NVME_APERTURE_STATUS_NOT_A_VA,
          "and it names itself rather than looking like a StorPort verdict");

    memcpy(bytes, &powered_off, sizeof(powered_off));
    CHECK(read_u64(bytes, 728) == UINT64_C(0xffffdd07f75ef000),
          "sart_base_va at 728");
    CHECK(read_u32(bytes, 736) == all_checks, "aperture_map_flags at 736");
}

int
main(void)
{
    test_abi_constants();
    test_the_mmio_gate_reports_whether_it_had_to_act();
    test_a_dead_domain_is_separable_from_a_bad_pointer();
    test_fields_round_trip_at_declared_offsets();
    test_the_three_timeout_sites_are_distinguishable();
    test_the_two_shapes_of_a_hello_timeout_are_distinguishable();
    test_the_ans2_reset_trace_is_unambiguous();
    test_every_derivation_gate_names_itself();
    test_cpu_status_separates_accepted_from_started();
    test_a_wrong_intra_page_offset_is_distinguishable_from_a_dead_domain();
    test_the_three_reasons_a_released_core_stays_silent_are_separable();
    test_the_power_on_barrier_is_distinguishable_from_never_running();
    test_pointer_timing_and_extraction_faults_are_separable();
    test_the_after_release_sample_separates_perturbation_from_a_lying_field();
    test_the_status_trajectory_records_more_than_the_first_step();
    test_inherited_state_is_separable_from_what_the_driver_did();
    test_find_adapter_and_bringup_failures_are_distinguishable();
    test_unread_mmio_is_not_reported_as_zero();
    test_read_only_policy_is_recorded();
    test_publish_target_distinguishes_the_fallback();

    if (failures != 0) {
        printf("AppleNvmeStartTelemetryTests: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleNvmeStartTelemetryTests: all checks passed\n");
    return 0;
}
