/* SPDX-License-Identifier: MIT */
/*
 * The start-telemetry ABI, and the sys_mem geometry decode it exists to
 * record.
 *
 * AppleBcmWifiTelemetry.h claimed to be "exercised by the host test that
 * round-trips this struct through a byte buffer". No such test existed --
 * which is how the header's own asserts ended up being the only thing between
 * an appended field and a decoder reading the wrong offset. This is that test.
 *
 * Two properties are pinned:
 *
 *   1. APPEND-ONLY. Every offset a shipped decoder learned in version 1 (168
 *      bytes) and version 2 (184) is still where it was, and version 3's
 *      fields start at 184. These are written out as literals ON PURPOSE: a
 *      test that recomputed them from the struct would agree with any layout
 *      the compiler chose and prove nothing.
 *
 *   2. The decode that produced the 2026-08-01 failure -- bank count and bank
 *      size -- against the numbers mainline and m1n1 supply.
 */
#include "AppleBcmWifiCore.h"
#include "AppleBcmWifiTelemetry.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

#define CHECK_OFFSET(field, expected)                                       \
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1, field) ==      \
              (size_t)(expected),                                           \
          #field " must stay at offset " #expected)

/* Forward-declared so a test that decodes bytes can sit next to the offsets
 * it decodes, instead of being pushed below the helper's definition. Two
 * append-blocks in a row hit that ordering trap. */
static uint32_t LoadLe32(const unsigned char *bytes);

/* ==========================================================================
 * 1. The record ABI
 * ========================================================================== */

static void
TestRecordSizeAndVersion(void)
{
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) == 1416u,
          "the v33 record is 1416 bytes");
    CHECK(APPLE_BCM_WIFI_TELEMETRY_VERSION == 33u,
          "the record version is 33");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   post_release_offsets) == 1360u,
          "version 33 appends at 1360, where version 32 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_step) == 1344u,
          "version 32 appends at 1344, where version 31 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   start_uptime_100ns) == 1328u,
          "version 31 appends at 1328, where version 30 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   arm_ioctl_before) == 1296u,
          "version 30 appends at 1296, where version 29 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_probe_attempted) == 1264u,
          "version 29 appends at 1264, where version 28 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_reedge_entered) == 1248u,
          "version 28 appends at 1248, where version 27 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_sys_mem_reset_asserted) == 1232u,
          "version 27 appends at 1232, where version 26 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   clk_ctl_prepare) == 1152u,
          "version 26 appends at 1152, where version 25 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   clk_ctl_predownload) == 1200u,
          "the pre-download power-domain sample sits at 1200");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_reached) == 1216u,
          "download_reached sits at 1216");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_sys_mem_reinit_entered) == 1128u,
          "version 25 appends at 1128, where version 24 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_sys_mem_reset_ctl_after) == 1148u,
          "d0_sys_mem_reset_ctl_after sits at 1148");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_entry_count) == 1112u,
          "version 24 appends at 1112, where version 23 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_attach_complete) == 1124u,
          "d0_attach_complete sits at 1124");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_native_size_value) == 1096u,
          "version 23 appends at 1096, where version 22 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_native_size_windowed_core) == 1104u,
          "tcm_native_size_windowed_core sits at 1104");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_boot_interrupts_before) == 1080u,
          "version 22 appends at 1080, where version 21 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_boot_interrupt_observed) == 1088u,
          "firmware_boot_interrupt_observed sits at 1088");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_level) == 1064u,
          "version 21 appends at 1064, where version 20 ended");
    /* The crash breadcrumb's recovered value. This is the field that names
     * the killing access after a bugcheck, so its offset is pinned. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_prior_step) == 1072u,
          "sizing_quirk_prior_step sits at 1072");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_io_type) == 1056u,
          "version 20 appends at 1056, where version 19 ended");
    /* The append-only property, checked as an offset rather than trusted:
     * version 19's first field must start exactly where version 18 ended, so
     * a v18 record on disk still decodes field-for-field. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_precondition) == 1048u,
          "version 19 appends at 1048, where version 18 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_command_status) == 1052u,
          "the quirk gate's config word follows it with no padding");
    CHECK(APPLE_BCM_WIFI_TELEMETRY_SIGNATURE == 0x54574241u,
          "the signature is still 'ABWT' and was NOT rotated by the bump");
    /* 440 is a multiple of the struct's 8-byte alignment, so the compiler adds
     * no tail padding the decoder would have to guess at. reserved6/7 are
     * what make that true; if they are dropped the size becomes 488 and this
     * fails before a record does. */
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) % 8u == 0u,
          "the record needs no implicit tail padding");
}

static void
TestVersion1OffsetsAreFrozen(void)
{
    CHECK_OFFSET(bar0_physical_address, 0);
    CHECK_OFFSET(bar2_physical_address, 8);
    CHECK_OFFSET(signature, 16);
    CHECK_OFFSET(version, 20);
    CHECK_OFFSET(size, 24);
    CHECK_OFFSET(stage, 28);
    CHECK_OFFSET(flags, 32);
    CHECK_OFFSET(terminal_status, 36);
    CHECK_OFFSET(backplane_status, 52);
    CHECK_OFFSET(chip_id, 100);
    CHECK_OFFSET(chip_revision, 104);
    CHECK_OFFSET(event_count, 128);
    CHECK_OFFSET(wifi_module, 132);
    CHECK_OFFSET(antenna_sku, 156);
    /* v1's whole record was 168 bytes, so the field that took over its
     * reserved0 slot must be the last thing inside it. */
    CHECK_OFFSET(backplane_detail, 164);
}

static void
TestVersion2OffsetsAreFrozen(void)
{
    CHECK_OFFSET(erom_core_count, 168);
    CHECK_OFFSET(erom_pointer, 172);
    CHECK_OFFSET(window_readback_mismatches, 176);
    CHECK_OFFSET(reserved1, 180);
}

static void
TestVersion3AppendsAt184(void)
{
    /* The append-only property, stated as the one offset that can violate
     * it: v3's first field must begin where v2's record ended. */
    CHECK_OFFSET(ram_size_derived, 184);
    CHECK_OFFSET(ram_size_limit, 188);
    CHECK_OFFSET(sys_mem_base_address, 192);
    CHECK_OFFSET(sys_mem_wrapper_address, 196);
    CHECK_OFFSET(sys_mem_ioctl_pre, 200);
    CHECK_OFFSET(sys_mem_reset_ctl_pre, 204);
    CHECK_OFFSET(sys_mem_ioctl_post, 208);
    CHECK_OFFSET(sys_mem_reset_ctl_post, 212);
    CHECK_OFFSET(sys_mem_coreinfo, 216);
    CHECK_OFFSET(sys_mem_bank_count, 220);
    CHECK_OFFSET(sys_mem_bank_count_mainline, 224);
    CHECK_OFFSET(sys_mem_banks_read, 228);
    CHECK_OFFSET(sys_mem_bank_total, 232);
    CHECK_OFFSET(sys_mem_bankinfo0, 236);
    CHECK_OFFSET(sys_mem_bankinfo1, 240);
    CHECK_OFFSET(sys_mem_bankinfo2, 244);
    CHECK_OFFSET(sys_mem_bankinfo3, 248);
    CHECK_OFFSET(reserved2, 252);
}

static void
TestVersion4AppendsAt256(void)
{
    /* Same property as v3's, one version on: v4's first field must begin
     * exactly where v3's record ended. */
    CHECK_OFFSET(sys_mem_core_revision, 256);
    CHECK_OFFSET(sys_mem_rom_bank_count, 260);
    CHECK_OFFSET(sys_mem_first_bank_index, 264);
    CHECK_OFFSET(sys_mem_bank_count_legacy, 268);
    CHECK_OFFSET(sys_mem_rom_bank_count_legacy, 272);
    CHECK_OFFSET(sys_mem_bankinfo4, 276);
    CHECK_OFFSET(sys_mem_bankinfo5, 280);
    CHECK_OFFSET(sys_mem_bankinfo6, 284);
    CHECK_OFFSET(sys_mem_bankinfo7, 288);
    CHECK_OFFSET(reserved3, 292);
}

/*
 * v5, the signed-boot block. Same append-only property, one version on: the
 * first field must begin exactly where v4's record ended, so a decoder that
 * only knows v4 still reads a v5 record correctly and simply stops at 296.
 *
 * firmware_vstatus's offset is called out separately because it is the field
 * the next boot is going to be read for: the host hands the firmware 0x28
 * ZERO bytes there, so anything non-zero in it was written by the signed
 * bootloader.
 */
static void
TestVersion5AppendsAt296(void)
{
    CHECK_OFFSET(firmware_boot_path, 296);
    CHECK_OFFSET(firmware_signed_step, 300);
    CHECK_OFFSET(firmware_seed_status, 304);
    CHECK_OFFSET(nvram_source_length, 308);
    CHECK_OFFSET(nvram_stripped_length, 312);
    CHECK_OFFSET(nvram_detail, 316);
    CHECK_OFFSET(firmware_image_length, 320);
    CHECK_OFFSET(firmware_trailer_address, 324);
    CHECK_OFFSET(firmware_trailer_length, 328);
    CHECK_OFFSET(firmware_seed_address, 332);
    CHECK_OFFSET(firmware_signature_address, 336);
    CHECK_OFFSET(firmware_signature_length, 340);
    CHECK_OFFSET(firmware_vstatus_address, 344);
    CHECK_OFFSET(firmware_memmap_address, 348);
    CHECK_OFFSET(firmware_heap_start, 352);
    CHECK_OFFSET(firmware_heap_end, 356);
    CHECK_OFFSET(firmware_reset_vector, 360);
    CHECK_OFFSET(firmware_shared_word_written, 364);
    CHECK_OFFSET(firmware_shared_word_last, 368);
    CHECK_OFFSET(firmware_wait_ms, 372);
    CHECK_OFFSET(firmware_vstatus, 376);
    CHECK_OFFSET(otp_detail, 416);
    CHECK_OFFSET(otp_first_words, 420);
    CHECK_OFFSET(reserved4, 436);
    /* The verification area is exactly BRCMF_VSTATUS_SIZE, so the whole thing
     * fits with nothing to choose about which words to keep. */
    CHECK(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                     ->firmware_vstatus) == 0x28u,
          "firmware_vstatus holds the whole 0x28-byte verification area");
}

/*
 * v6, the device-liveness block. Same append-only property: the first field
 * must begin exactly where v5's record ended, so a decoder that only knows v5
 * still reads a v6 record and simply stops at 440.
 */
static void
TestVersion6AppendsAt440(void)
{
    CHECK_OFFSET(firmware_liveness, 440);
    CHECK_OFFSET(firmware_liveness_at_failure, 444);
    CHECK_OFFSET(firmware_link_status, 448);
    CHECK_OFFSET(firmware_config_vendor_device, 452);
    CHECK_OFFSET(firmware_config_command_status, 456);
    CHECK_OFFSET(firmware_config_bar2_base, 460);
    CHECK_OFFSET(firmware_backplane_probe, 464);
    CHECK_OFFSET(firmware_settle_ms, 468);
    CHECK_OFFSET(firmware_poll_iterations, 472);
    CHECK_OFFSET(reserved5, 476);
}

/* v7, the mailbox gate. Appends at 480; v6's reserved5 keeps its offset
 * because 0.14.0.0 shipped v6 to hardware. */
static void
TestVersion7AppendsAt480(void)
{
    CHECK_OFFSET(firmware_mailbox_probe, 480);
    CHECK_OFFSET(firmware_mailbox_signalled, 484);
    CHECK_OFFSET(reserved6, 488);
    CHECK_OFFSET(reserved7, 492);
}

/* v8, the BAR2-window block. Appends at 496. */
static void
TestVersion8AppendsAt496(void)
{
    CHECK_OFFSET(firmware_bar2_window_before, 496);
    CHECK_OFFSET(firmware_bar2_window_after, 500);
    CHECK_OFFSET(firmware_bar0_window1_before, 504);
    CHECK_OFFSET(firmware_bar0_window1_after, 508);
    CHECK_OFFSET(firmware_vendor_windows_restored, 512);
    CHECK_OFFSET(firmware_arm_ioctl_post, 516);
    CHECK_OFFSET(firmware_arm_reset_ctl_post, 520);
    CHECK_OFFSET(firmware_chipcommon_watchdog, 524);
}

/* v9, the vendor-window set and the image read-back. Appends at 528. */
static void
TestVersion9AppendsAt528(void)
{
    CHECK_OFFSET(firmware_cfg_bar0_window2, 528);
    CHECK_OFFSET(firmware_cfg_core2_window1, 532);
    CHECK_OFFSET(firmware_cfg_core2_window2, 536);
    CHECK_OFFSET(firmware_cfg_subsystem_control, 540);
    CHECK_OFFSET(firmware_bar2_window_at_download, 544);
    CHECK_OFFSET(firmware_image_readback_first, 548);
    CHECK_OFFSET(firmware_image_readback_last, 552);
    CHECK_OFFSET(firmware_image_readback_ok, 556);
}

/* v10, the posted-write aperture probe. Appends at 560. */
static void
TestVersion10AppendsAt560(void)
{
    CHECK_OFFSET(firmware_aperture_probe_status, 560);
    CHECK_OFFSET(firmware_aperture_probe_ok, 564);
}

/* v11, the TCM aperture sizing quirk. Appends at 568. */
static void
TestVersion11AppendsAt568(void)
{
    CHECK_OFFSET(firmware_bar2_config_before, 568);
    CHECK_OFFSET(firmware_bar2_config_after, 572);
}

/* v12, the sizing-quirk kill switch. Appends at 576. */
static void
TestVersion12AppendsAt576(void)
{
    CHECK_OFFSET(firmware_sizing_quirk_enabled, 576);
    CHECK_OFFSET(firmware_sizing_quirk_ran, 580);
    CHECK_OFFSET(firmware_sizing_quirk_prior_run, 584);
    CHECK_OFFSET(firmware_aperture_probe_enabled, 588);
    CHECK_OFFSET(reserved9, 592);
    CHECK_OFFSET(reserved10, 596);
    /* THE INVARIANT THE DIAG GENERATOR DEPENDS ON: every shipped version has
     * a UNIQUE record size, so a decoder can map size -> version without
     * reading the version field. v13 briefly violated it at 592 and broke
     * --check for every driver, not just this one. */
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 592u,
          "v13 must not share v12's 592-byte size");
}

/*
 * v14, the TCM aperture decision block. Appends at 600.
 *
 * These offsets matter more than most: the whole point of the block is that
 * an operator can answer the BAR2 question from ONE boot's registry record,
 * offline, with a byte offset and no driver source. tcm_first_write_address
 * is the one 64-bit field outside the header, so its alignment is pinned
 * explicitly -- padding in front of it would move every field after it.
 */
static void
TestVersion14AppendsAt600(void)
{
    CHECK_OFFSET(tcm_granted_length, 600);
    CHECK_OFFSET(tcm_cfg_bar2_window, 604);
    CHECK_OFFSET(tcm_window_base, 608);
    CHECK_OFFSET(tcm_window_length, 612);
    CHECK_OFFSET(tcm_first_write_offset, 616);
    CHECK_OFFSET(tcm_first_write_within_grant, 620);
    CHECK_OFFSET(tcm_first_write_address, 624);
    CHECK_OFFSET(tcm_first_write_performed, 632);
    CHECK_OFFSET(tcm_decode_proven, 636);
    CHECK_OFFSET(tcm_gate, 640);
    CHECK_OFFSET(tcm_refusal_verdict, 644);
    CHECK_OFFSET(tcm_refusal_offset, 648);
    CHECK_OFFSET(tcm_refusal_length, 652);
    CHECK_OFFSET(tcm_refusal_count, 656);
    CHECK_OFFSET(reserved11, 660);
    /* 624 is 8-aligned, so the uint64 needs no padding in front of it and the
     * record needs none behind it. Stated as arithmetic rather than trusted. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_first_write_address) % 8u == 0u,
          "the 64-bit first-write address is naturally aligned");
    /* The size-to-version bijection the diag generator depends on. */
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 600u,
          "v14 must not share v13's 600-byte size");
}

/*
 * v15, the config-space-only aperture evidence. Appends at 664.
 *
 * Every field here is filled from a root-complex-terminated read. That is the
 * property the whole block turns on, and it is stated as a test so it is not
 * merely a comment: after the posted-write probe HUNG the machine, "cannot
 * fault" stopped being the safety bar and "cannot fail to complete" replaced
 * it.
 */
static void
TestVersion15AppendsAt664(void)
{
    CHECK_OFFSET(tcm_cfg_bar0_window1, 664);
    CHECK_OFFSET(tcm_cfg_bar0_window2, 668);
    CHECK_OFFSET(tcm_cfg_core2_window1, 672);
    CHECK_OFFSET(tcm_cfg_core2_window2, 676);
    CHECK_OFFSET(tcm_cfg_subsystem_control, 680);
    CHECK_OFFSET(tcm_bar2_config_ext, 684);
    CHECK_OFFSET(tcm_bar2_config_ext_ok, 688);
    CHECK_OFFSET(tcm_fn1_reference_window, 692);
    CHECK_OFFSET(tcm_probe_refuted, 696);
    CHECK_OFFSET(reserved12, 700);
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 664u,
          "v15 must not share v14's 664-byte size");
}

/*
 * v16, the teardown breadcrumb. Appends at 704.
 *
 * teardown_stage's offset is the one that matters most here: it is read after
 * a bugcheck, from a record that may have been written mid-unwind, by someone
 * who has an address and nothing else.
 */
static void
TestVersion16AppendsAt704(void)
{
    CHECK_OFFSET(teardown_stage, 704);
    CHECK_OFFSET(teardown_flags, 708);
    CHECK_OFFSET(prepare_hardware_count, 712);
    CHECK_OFFSET(prepare_hardware_failures, 716);
    CHECK_OFFSET(release_hardware_count, 720);
    CHECK_OFFSET(publish_irql_refusals, 724);
    CHECK_OFFSET(start_generation, 728);
    CHECK_OFFSET(reserved13, 732);
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 704u,
          "v16 must not share v15's 704-byte size");
}

/*
 * v17, the BAR-config descriptor and the BAR0 backplane route. Appends at 736.
 *
 * THE TWO ARRAYS ARE WHY THIS TEST IS NOT OPTIONAL. Every field before them is
 * a scalar, and a compiler that inserted padding would have to do it in front
 * of a uint32_t -- which it cannot. bar_config_indirect[8] is the first
 * aggregate in the whole record, and an aggregate is the one construct whose
 * alignment a compiler is free to raise. If it ever did, every offset after
 * 736 would move and the diag decoder -- which reads them by byte offset out
 * of a registry blob, with no access to this header -- would silently report
 * the wrong register as the wrong thing.
 */
static void
TestVersion17AppendsAt736(void)
{
    CHECK_OFFSET(bar_config_indirect, 736);
    CHECK_OFFSET(bar_config_ext, 768);
    CHECK_OFFSET(bar_config_ext_ok, 800);
    CHECK_OFFSET(bar_config_paths_agree, 804);
    CHECK_OFFSET(cfg_bar2_base_lo, 808);
    CHECK_OFFSET(cfg_bar2_base_hi, 812);
    CHECK_OFFSET(cfg_command_status_at_plan, 816);
    CHECK_OFFSET(cfg_command_status_after_quirk, 820);
    CHECK_OFFSET(sizing_quirk_default, 824);
    CHECK_OFFSET(sizing_quirk_self_disabled, 828);
    CHECK_OFFSET(sizing_quirk_survived_previous, 832);
    CHECK_OFFSET(bar2_config_ext_after, 836);
    CHECK_OFFSET(bar2_config_changed, 840);
    CHECK_OFFSET(tcm_backend, 844);
    CHECK_OFFSET(tcm_backplane_enabled, 848);
    CHECK_OFFSET(tcm_backplane_base, 852);
    CHECK_OFFSET(tcm_backplane_low_address, 856);
    CHECK_OFFSET(tcm_backplane_high_address, 860);
    CHECK_OFFSET(tcm_backplane_plan_verdict, 864);
    CHECK_OFFSET(tcm_backplane_probe_stage, 868);
    CHECK_OFFSET(tcm_backplane_low_saved, 872);
    CHECK_OFFSET(tcm_backplane_low_readback1, 876);
    CHECK_OFFSET(tcm_backplane_low_readback2, 880);
    CHECK_OFFSET(tcm_backplane_high_saved, 884);
    CHECK_OFFSET(tcm_backplane_high_readback1, 888);
    CHECK_OFFSET(tcm_backplane_high_readback2, 892);
    CHECK_OFFSET(tcm_backplane_probe_status, 896);
    CHECK_OFFSET(tcm_backplane_window_moves, 900);
    CHECK_OFFSET(tcm_backplane_bytes_written, 904);
    CHECK_OFFSET(reserved14, 908);
}

/* Version 18 appends the EROM address-descriptor capture and the pre-write
 * read sweep. Literals on purpose: the whole value of this block is that it
 * disagrees with a compiler that reorders or pads. */
static void
TestVersion18AppendsAt912(void)
{
    CHECK_OFFSET(erom_region_count, 912);
    CHECK_OFFSET(erom_regions_truncated, 916);
    CHECK_OFFSET(erom_ram_region_found, 920);
    CHECK_OFFSET(erom_ram_region_base, 924);
    CHECK_OFFSET(erom_ram_region_size, 928);
    CHECK_OFFSET(erom_ram_region_core, 932);
    CHECK_OFFSET(erom_largest_slave_found, 936);
    CHECK_OFFSET(erom_largest_slave_base, 940);
    CHECK_OFFSET(erom_largest_slave_size, 944);
    CHECK_OFFSET(erom_largest_slave_core, 948);
    CHECK_OFFSET(erom_sysmem_region_count, 952);
    CHECK_OFFSET(erom_sysmem_regions, 956);
    CHECK_OFFSET(tcm_backplane_sweep_pages, 1020);
    CHECK_OFFSET(tcm_backplane_sweep_done, 1024);
    CHECK_OFFSET(tcm_backplane_sweep_last_address, 1028);
    CHECK_OFFSET(tcm_backplane_sweep_status, 1032);
    CHECK_OFFSET(tcm_backplane_sweep_first_word, 1036);
    CHECK_OFFSET(tcm_backplane_sweep_last_word, 1040);
    CHECK_OFFSET(reserved15, 1044);
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 736u,
          "v17 must not share v16's 736-byte size");
}

/*
 * The probe's stage ladder must stay MONOTONIC in the order the accesses are
 * issued, because that is the only thing that makes it readable after a
 * bugcheck: the killing access is the one AFTER the last recorded stage. A
 * renumbering that broke the ordering would turn every such record into a
 * guess.
 *
 * The two terminal failures sit ABOVE every progress value on purpose --
 * WINDOW_FAILED (the driver refused, nothing was issued) and MISMATCH (every
 * access completed and the data was wrong) are outcomes, not positions, and
 * conflating them with progress is exactly the mistake backplane_detail 23
 * made in an earlier version of this driver.
 */
static void
TestBackplaneProbeStagesAreOrdered(void)
{
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_NOT_RUN == 0,
          "NOT_RUN is zero, so a zeroed record reads as 'never ran'");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_ARMED <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_LOW,
          "armed precedes the first read");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_LOW <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_HIGH,
          "the low word is saved before the high one");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_HIGH <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_WRITTEN,
          "both words are saved before either is written");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_WRITTEN <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_READ,
          "pattern 1 is written before it is read");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_READ <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_WRITTEN,
          "pattern 1 is read before pattern 2 is written");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_WRITTEN <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_READ,
          "pattern 2 is written before it is read");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_READ <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_RESTORED,
          "the saved words are restored last");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_RESTORED <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PROVEN,
          "PROVEN is only reachable after the restore");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_WINDOW_FAILED >
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PROVEN,
          "the outcomes sit above every progress value");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_MISMATCH >
              APPLE_BCM_WIFI_BACKPLANE_PROBE_WINDOW_FAILED,
          "and MISMATCH is distinguishable from WINDOW_FAILED");
}

/*
 * The shipped default must read, from the record alone, as "nothing was
 * issued". A decoder that cannot tell a refusal from an untaken path is worth
 * nothing, and every field below is the one a reader checks first.
 */
static void
TestBackplaneRouteDefaultReadsAsUntaken(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    CHECK(record.tcm_backend == (uint32_t)APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "a zeroed record selects no TCM route at all");
    CHECK(record.tcm_backplane_enabled == 0u,
          "and reports the route knob as unset");
    CHECK(record.tcm_backplane_probe_stage ==
              (uint32_t)APPLE_BCM_WIFI_BACKPLANE_PROBE_NOT_RUN,
          "and reports that the round trip never ran");
    CHECK(record.tcm_backplane_bytes_written == 0u,
          "and that no firmware byte reached the chip");
    CHECK((uint32_t)APPLE_BCM_WIFI_TCM_BACKEND_BAR2 !=
              (uint32_t)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE,
          "the two routes are distinguishable in the record, so 'BAR2 was "
          "never merely unselected' stays readable");
}

/*
 * The unwind contract, stated as values a post-mortem reader depends on.
 *
 * NONE must be 0 so a record written before any teardown reads as "the unwind
 * never started" rather than as a stage. RELEASE_COMPLETE must be the highest
 * value so "did the unwind finish" is a single comparison, not a set
 * membership test, for someone reading bytes out of a hive.
 */
static void
TestTeardownStagesAreOrdered(void)
{
    CHECK(APPLE_BCM_WIFI_TEARDOWN_NONE == 0,
          "a zeroed record means the unwind never started");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNWIND <
              APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED,
          "PrepareHardware's own unwind runs in order");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED <
              APPLE_BCM_WIFI_TEARDOWN_RELEASE_ENTERED,
          "PrepareHardware unwinds BEFORE the framework runs "
          "EvtDeviceReleaseHardware -- which it does even after a FAILED "
          "PrepareHardware, which is why every release is idempotent");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE == 10,
          "RELEASE_COMPLETE is the terminal stage");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE >
              APPLE_BCM_WIFI_TEARDOWN_RELEASE_UNMAPPED,
          "\"did the unwind finish\" must be one comparison");
    /* The held-resource bits must be distinct powers of two: they are OR'd
     * into one word and read back bit by bit. */
    CHECK((APPLE_BCM_WIFI_TEARDOWN_HELD_BAR0 |
           APPLE_BCM_WIFI_TEARDOWN_HELD_BAR2 |
           APPLE_BCM_WIFI_TEARDOWN_HELD_DART |
           APPLE_BCM_WIFI_TEARDOWN_HELD_BUS_INTERFACE |
           APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT |
           APPLE_BCM_WIFI_TEARDOWN_HELD_FIRMWARE_READY |
           APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT_PHASE) == 0x7fu,
          "the seven held-resource bits are distinct and contiguous");
}

/*
 * THE SHAPE A CLEAN REFUSE-AND-UNWIND MUST PRODUCE. This is what the next
 * live record should look like, and it is written down so a deviation is a
 * diff rather than a judgement call.
 */
static void
TestCleanUnwindRecordShape(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.tcm_gate = APPLE_BCM_WIFI_TCM_GATE_PROBE_REFUTED;
    record.teardown_stage = APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE;
    /* PrepareHardware released everything, so ReleaseHardware found nothing
     * still held EXCEPT the interrupt object, which the framework owns and
     * destroys with the device -- the driver never releases it. */
    record.teardown_flags = APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT;
    record.prepare_hardware_count = 1u;
    record.prepare_hardware_failures = 1u;
    record.release_hardware_count = 1u;
    record.publish_irql_refusals = 0u;
    record.start_generation = 5u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[704]) == APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE,
          "the unwind ran to completion and says so at +704");
    CHECK(LoadLe32(&bytes[708]) == APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT,
          "only the framework-owned interrupt was still held at +708");
    CHECK((LoadLe32(&bytes[708]) & APPLE_BCM_WIFI_TEARDOWN_HELD_DART) == 0u,
          "the DART client was NOT still held -- a set bit here would be the "
          "ownership disagreement that produces a use-after-free on removal");
    CHECK(LoadLe32(&bytes[724]) == 0u,
          "no publish was ever attempted above PASSIVE_LEVEL");
    CHECK(LoadLe32(&bytes[728]) == 5u,
          "the cross-removal start generation decodes at +728");
    CHECK(record.prepare_hardware_failures == record.prepare_hardware_count,
          "every attempt refused, which is the designed outcome");
}

/*
 * THE REFUTATION, PINNED. The posted-write probe hung the machine on
 * 2026-08-01; gate 8 is the shipped terminal state and gates 5/6/7 are dead
 * history that must keep their numbers because records carrying them exist.
 */
static void
TestPostedProbeIsRefuted(void)
{
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_REFUTED == 8,
          "gate 8 is the shipped terminal state: no mechanism can prove "
          "decode, on purpose");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_FAILED == 5 &&
              APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN == 6 &&
              APPLE_BCM_WIFI_TCM_GATE_PROBE_UNREADABLE == 7,
          "the probe's gate numbers are frozen even though it is gone -- "
          "0.24.0.0 records carrying them exist");
    /* The reference value is fn1's, and it is recorded, never written. */
    CHECK(APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE == 0x19000000u,
          "the fn1 reference window is BCM4377_PCIECFG_BAR2_WINDOW_DEFAULT");
}

/*
 * The gate enum is what a reader decodes tcm_gate with, so its values are
 * part of the on-disk contract exactly as the stage and backplane-detail
 * enumerators are. NOT_REACHED must stay 0 so a zeroed record reads as "the
 * decision was never taken" rather than as a verdict.
 */
static void
TestTcmGateEnumIsStable(void)
{
    CHECK(APPLE_BCM_WIFI_TCM_GATE_NOT_REACHED == 0,
          "a zeroed record means the aperture decision was never reached");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PLAN_RECORDED == 1, "gate 1 is recorded");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_WINDOW_UNPROVEN == 2,
          "gate 2 is window-unproven");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_OUTSIDE_GRANT == 3,
          "gate 3 is outside the granted length");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED == 4,
          "gate 4 is the default: probe off, so no proof, so no access");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_FAILED == 5, "gate 5 is probe-failed");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN == 6,
          "gate 6 is the only value that permits a TCM access");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_UNREADABLE == 7,
          "gate 7 is config space refusing mid-probe");
    /* The refusal code the choke point stamps must not collide with an
     * existing backplane detail, and it must be the highest one, because the
     * enum is append-only for the same reason the record is. */
    CHECK(APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN == 37,
          "the decode-unproven refusal is backplane detail 37");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN !=
              APPLE_BCM_WIFI_BACKPLANE_TCM_WINDOW_UNPROVEN,
          "\"the window was never derived\" and \"the window was derived and "
          "nothing proved the silicon backs it\" are different diagnoses");
}

static uint32_t
LoadLe32(const unsigned char *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/*
 * THE PROPERTY THE WHOLE v14 BLOCK EXISTS FOR: the record answers the BAR2
 * question with no write having been performed.
 *
 * This is the shape the next live boot is expected to produce with both A/B
 * knobs off -- the first store's address is known to the byte, and
 * tcm_first_write_performed proves it was never issued.
 */
static void
TestApertureRecordAnswersWithoutWriting(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.bar2_physical_address = 0xc1000000ull;
    record.bar2_length = 0x1000000u;
    record.tcm_granted_length = 0x1000000u;
    record.tcm_cfg_bar2_window = 0u;
    record.tcm_window_base = 0x200000u;
    record.tcm_window_length = 0x2e0000u;
    record.tcm_first_write_offset = 0x200000u;
    record.tcm_first_write_within_grant = 1u;
    record.tcm_first_write_address = 0xc1000000ull + 0x200000ull;
    record.tcm_first_write_performed = 0u;
    record.tcm_decode_proven = 0u;
    record.tcm_gate = APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[600]) == 0x1000000u,
          "the granted BAR2 length decodes at +600");
    CHECK(LoadLe32(&bytes[604]) == 0u, "config 0x84 decodes at +604 as zero");
    CHECK(LoadLe32(&bytes[608]) == 0x200000u,
          "the computed window base decodes at +608");
    CHECK(LoadLe32(&bytes[612]) == 0x2e0000u,
          "the computed window length decodes at +612");
    CHECK(LoadLe32(&bytes[616]) == 0x200000u,
          "the first write offset decodes at +616");
    CHECK(LoadLe32(&bytes[624]) == 0xc1200000u && LoadLe32(&bytes[628]) == 0u,
          "the first write's PHYSICAL address decodes at +624 as "
          "bar2_physical + RamBase");
    CHECK(LoadLe32(&bytes[632]) == 0u,
          "and it was NEVER PERFORMED -- which is the whole point");
    CHECK(LoadLe32(&bytes[640]) == APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED,
          "the gate that refused decodes at +640");
    /* The window fits the grant and the aperture is still unproven: exactly
     * the state that makes "it fits" not permission. */
    CHECK(record.tcm_window_base + record.tcm_window_length <=
              record.tcm_granted_length,
          "the computed window fits inside the granted length");
    CHECK(record.tcm_decode_proven == 0u,
          "and fitting proves nothing about what the silicon decodes");
}

/*
 * The round trip the header advertises: fill the struct, view it as bytes, and
 * read the values back by the offsets the decoder uses. This is what proves
 * the offsets above describe the bytes that actually land in the registry,
 * not just names in a header.
 */
static void
TestRecordRoundTripsThroughBytes(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_BCM_WIFI_TELEMETRY_SIGNATURE;
    record.version = APPLE_BCM_WIFI_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED;
    record.backplane_detail = APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE;

    /* The exact shape of the live 2026-08-01 failure, plus what the new
     * fields would have carried. */
    record.ram_size_derived = 0u;
    record.ram_size_limit = APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE;
    record.sys_mem_base_address = 0x18024000u;
    record.sys_mem_wrapper_address = 0x18124000u;
    record.sys_mem_reset_ctl_pre = APPLE_BCM_WIFI_AI_RESET;
    record.sys_mem_ioctl_post = APPLE_BCM_WIFI_AI_IOCTL_CLK;
    /* The values the live 2026-08-01 record carried, and the ones the fixed
     * decode produces from the same coreinfo. */
    record.sys_mem_coreinfo = 0x08171800u;
    record.sys_mem_bank_count = 23u;
    record.sys_mem_bank_count_mainline = 0u;
    record.sys_mem_banks_read = 4u;
    record.sys_mem_bank_total = 0x80000u;
    record.sys_mem_bankinfo0 = 0x0000000fu;
    record.sys_mem_bankinfo3 = 0xffffffffu;
    record.sys_mem_core_revision = 12u;
    record.sys_mem_rom_bank_count = 8u;
    record.sys_mem_first_bank_index = 8u;
    record.sys_mem_bankinfo7 = 0x0000000fu;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[16]) == APPLE_BCM_WIFI_TELEMETRY_SIGNATURE,
          "signature decodes at +16");
    CHECK(LoadLe32(&bytes[24]) == 1416u, "size decodes at +24 as 1416");
    CHECK(LoadLe32(&bytes[164]) == 23u,
          "backplane_detail decodes at +164 as RAM_SIZE_IMPLAUSIBLE");
    CHECK(LoadLe32(&bytes[184]) == 0u, "ram_size_derived decodes at +184");
    CHECK(LoadLe32(&bytes[188]) == (4u * 1024u * 1024u),
          "ram_size_limit decodes at +188 as BRCMF_CHIP_MAX_MEMSIZE");
    CHECK(LoadLe32(&bytes[192]) == 0x18024000u,
          "sys_mem_base_address decodes at +192 (m1n1 trace_wlan.py:470)");
    CHECK(LoadLe32(&bytes[196]) == 0x18124000u,
          "sys_mem_wrapper_address decodes at +196");
    CHECK(LoadLe32(&bytes[216]) == 0x08171800u,
          "sys_mem_coreinfo decodes at +216");
    CHECK(LoadLe32(&bytes[220]) == 23u, "sys_mem_bank_count decodes at +220");
    CHECK(LoadLe32(&bytes[224]) == 0u,
          "sys_mem_bank_count_mainline decodes at +224");
    CHECK(LoadLe32(&bytes[256]) == 12u,
          "sys_mem_core_revision decodes at +256");
    CHECK(LoadLe32(&bytes[260]) == 8u,
          "sys_mem_rom_bank_count decodes at +260");
    CHECK(LoadLe32(&bytes[288]) == 0x0000000fu,
          "sys_mem_bankinfo7 decodes at +288");
    CHECK(LoadLe32(&bytes[236]) == 0x0000000fu,
          "sys_mem_bankinfo0 decodes at +236");
    CHECK(LoadLe32(&bytes[248]) == 0xffffffffu,
          "sys_mem_bankinfo3 decodes at +248");

    /* A v1 decoder reading this record must still get every v1 field right;
     * that is the whole point of appending. */
    CHECK(LoadLe32(&bytes[28]) == APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED,
          "a v1 decoder still finds stage at +28");
}

/*
 * The codes that used to be one code. 22 stays defined and stays unused; 23
 * keeps its number; 29..32 are the split.
 */
static void
TestBackplaneDetailCodesAreStable(void)
{
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_UP == 22,
          "22 is retired but must never be reused");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE == 23,
          "23 keeps its number, narrowed to the bound rejection only");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BROUGHT_UP == 26, "26 unchanged");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_IN_RESET == 27, "27 unchanged");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED == 28,
          "28 unchanged");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_WRAPPER_UNREADABLE == 29, "29 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE == 30, "30 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_COUNT_INVALID == 31, "31 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED == 32, "32 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_INDEX_OUT_OF_RANGE == 33,
          "33 new");
}

/* ==========================================================================
 * 2. The sys_mem geometry decode
 * ========================================================================== */

static void
TestBankSizeMatchesMainline(void)
{
    /* ((bankinfo & 0x7f) + 1) * 8192, chip.c:579-591. */
    CHECK(AppleBcmWifiSysMemBankSize(0x00000000u) == 8192u,
          "a zero bankinfo is one 8 KiB unit, not zero bytes");
    CHECK(AppleBcmWifiSysMemBankSize(0x0000000fu) == 128u * 1024u,
          "bankinfo 0x0f is a 128 KiB bank -- the BCM4388 bank size");
    CHECK(AppleBcmWifiSysMemBankSize(0x0000007fu) == 1024u * 1024u,
          "the maximum bank is 1 MiB");
    /* Only the low seven bits are size. RETNTRAM (0x10000) and everything
     * above it must not leak into the arithmetic. */
    CHECK(AppleBcmWifiSysMemBankSize(0xffffff8fu) ==
              AppleBcmWifiSysMemBankSize(0x0000000fu),
          "bits outside SOCRAM_BANKINFO_SZMASK are ignored");
    CHECK(AppleBcmWifiSysMemBankSize(0xffffffffu) == 1024u * 1024u,
          "an all-ones bankinfo saturates at 1 MiB, so 31 of them are 31 MiB "
          "-- above BRCMF_CHIP_MAX_MEMSIZE, which is how a non-answering "
          "register block gets rejected instead of trusted");
}

/*
 * The decode that cost two boots, pinned against the live coreinfo.
 *
 * 0x08171800 was read from a healthy, up, correctly-addressed BCM4388 sys_mem
 * core on 2026-08-01. Every assertion below is either that value or a field
 * definition out of Broadcom's sbsysmem.h; none of them is fitted to make a
 * number come out right.
 */
static void
TestSysMemGeometryDecodesTheLiveCoreInfo(void)
{
    struct apple_bcm_wifi_sysmem_geometry geometry;

    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 12u, &geometry) == 1,
          "the live coreinfo decodes to a usable geometry at rev 12");
    CHECK(geometry.used_new_layout == 1u,
          "rev 12 selects the NEW fields (siutils.c:7045, and sbsysmem.h says "
          "the old ones are obsolete 'in rev 12')");
    CHECK(geometry.sram_banks == 23u,
          "bits [23:16] of 0x08171800 are 0x17 == 23 SRAM banks");
    CHECK(geometry.rom_banks == 8u,
          "bits [31:24] are 0x08 == 8 ROM banks");
    CHECK(geometry.first_sram_bank == 8u,
          "the walk starts past the ROM banks (siutils.c:7057, `i + nrb`)");

    /* The two readings that produced the failure, kept as regression pins. */
    CHECK(geometry.socram_sram_banks == 0u,
          "brcmfmac's SOCRAM field (bits [7:4]) reads 0 out of this coreinfo "
          "-- this number IS the 2026-08-01 bug");
    CHECK(geometry.legacy_sram_banks == 0u,
          "the pre-rev-12 sys_mem field (bits [4:0]) also reads 0, so the "
          "legacy layout was not the answer either");

    /* The arithmetic that ties the decode to m1n1's independent observation.
     * 23 banks of 128 KiB is 0x2e0000, to the byte. */
    CHECK(23u * AppleBcmWifiSysMemBankSize(0x0000000fu) == 0x2e0000u,
          "23 banks of 128 KiB reproduce m1n1's observed SRAM_SIZE exactly");

    /* And the trap that pattern-matching would have fallen into: 0x18 == 24
     * also appears in this word, at bits [12:8], and 24 banks is 0x300000 --
     * OVER the real RAM, which is the frozen-guest direction. No field in
     * sbsysmem.h puts the count there. */
    CHECK(((0x08171800u >> 8) & 0x1fu) == 24u,
          "bits [12:8] really are 24, which is why the field layout had to be "
          "read rather than guessed");
    CHECK(24u * AppleBcmWifiSysMemBankSize(0x0000000fu) > 0x2e0000u,
          "and 24 banks would have derived MORE RAM than the part has");
}

static void
TestSysMemGeometryLayoutGate(void)
{
    struct apple_bcm_wifi_sysmem_geometry geometry;

    /* Below rev 12 the same word must be read with the old fields
     * (sbsysmem.h:115-118): SRNB bits [4:0], ROMNB bits [9:5]. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x000001a7u, 11u, &geometry) == 1,
          "a pre-rev-12 core decodes with the legacy fields");
    CHECK(geometry.used_new_layout == 0u, "rev 11 is below the gate");
    CHECK(geometry.sram_banks == 0x07u,
          "legacy SRNB is bits [4:0]: 0x1a7 & 0x1f == 7");
    CHECK(geometry.rom_banks == 0x0du,
          "legacy ROMNB is bits [9:5]: (0x1a7 & 0x3e0) >> 5 == 13");
    CHECK(geometry.first_sram_bank == 0x0du, "and the walk still skips them");

    /* Rev 12 exactly is the first revision on the new side of the gate. */
    memset(&geometry, 0, sizeof(geometry));
    (void)AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 11u, &geometry);
    CHECK(geometry.used_new_layout == 0u && geometry.sram_banks == 0u,
          "the live coreinfo read with the legacy fields gives 0 banks, so an "
          "inverted gate is visible as a refusal, not a wrong size");
    memset(&geometry, 0, sizeof(geometry));
    (void)AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 12u, &geometry);
    CHECK(geometry.used_new_layout == 1u, "rev 12 is inclusive");
}

static void
TestSysMemGeometryRefusals(void)
{
    struct apple_bcm_wifi_sysmem_geometry geometry;

    /* Zero SRAM banks is a refusal, never a zero-sized answer. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0u, 12u, &geometry) == 0 &&
              geometry.sram_banks == 0u,
          "a zero coreinfo is refused");

    /* An all-ones coreinfo decodes to 255 SRAM banks after 255 ROM banks,
     * which runs far past the bank-index space; it must be refused on the
     * INDEX rule, not summed into a plausible-looking size. The driver also
     * rejects 0xffffffff outright before this, as si_sysmem_size() does. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0xffffffffu, 12u, &geometry) == 0,
          "an all-ones coreinfo is refused");
    CHECK(geometry.sram_banks == 255u && geometry.rom_banks == 255u,
          "and the refusal still reports what it decoded");

    /* Exactly at the boundary: the last index the walk touches must stay
     * below SYSMEM_BANKIDX_ROM_MASK, where bit 7 stops being an index. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x00800000u, 12u, &geometry) == 1 &&
              geometry.sram_banks == 128u && geometry.rom_banks == 0u,
          "128 banks starting at 0 ends at index 127, the last legal one");
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x01800000u, 12u, &geometry) == 0,
          "128 banks starting at 1 would reach index 128 and is refused");

    /* NULL is accepted so a caller that only wants the verdict can pass it. */
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 12u, NULL) == 1,
          "Geometry is optional");
}

/*
 * The bound, checked against the part rather than against mainline alone.
 * If the derived size on a 4388 ever legitimately exceeded this, the bound
 * would be the bug; it does not.
 */
static void
TestMaxMemsizeAdmitsThisPart(void)
{
    CHECK(APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE == 4u * 1024u * 1024u,
          "BRCMF_CHIP_MAX_MEMSIZE is 4 MiB (chip.c:94)");
    CHECK(0x2e0000u < APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE,
          "m1n1's observed 4388 SRAM_SIZE is inside the bound, so a truthful "
          "read cannot trip it and the bound is not the defect");
    CHECK((APPLE_BCM_WIFI_SYSMEM_MAX_BANK_INDEX + 1u) *
                  AppleBcmWifiSysMemBankSize(0xffffffffu) >
              APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE,
          "a fully saturated walk is still caught by the bound");
}

int
main(void)
{
    TestRecordSizeAndVersion();
    TestVersion1OffsetsAreFrozen();
    TestVersion2OffsetsAreFrozen();
    TestVersion3AppendsAt184();
    TestVersion4AppendsAt256();
    TestVersion5AppendsAt296();
    TestVersion6AppendsAt440();
    TestVersion7AppendsAt480();
    TestVersion8AppendsAt496();
    TestVersion9AppendsAt528();
    TestVersion10AppendsAt560();
    TestVersion11AppendsAt568();
    TestVersion12AppendsAt576();
    TestVersion14AppendsAt600();
    TestVersion15AppendsAt664();
    TestVersion16AppendsAt704();
    TestVersion17AppendsAt736();
    TestVersion18AppendsAt912();
    TestBackplaneProbeStagesAreOrdered();
    TestBackplaneRouteDefaultReadsAsUntaken();
    TestTeardownStagesAreOrdered();
    TestCleanUnwindRecordShape();
    TestTcmGateEnumIsStable();
    TestPostedProbeIsRefuted();
    TestApertureRecordAnswersWithoutWriting();
    TestRecordRoundTripsThroughBytes();
    TestBackplaneDetailCodesAreStable();
    TestBankSizeMatchesMainline();
    TestSysMemGeometryDecodesTheLiveCoreInfo();
    TestSysMemGeometryLayoutGate();
    TestSysMemGeometryRefusals();
    TestMaxMemsizeAdmitsThisPart();

    if (g_failures != 0) {
        fprintf(stderr, "AppleBcmWifi telemetry tests: %d failure(s)\n",
                g_failures);
        return 1;
    }
    printf("AppleBcmWifi telemetry tests: all passed\n");
    return 0;
}
