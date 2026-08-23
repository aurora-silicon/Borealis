/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DART_TELEMETRY_H
#define APPLE_DART_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleDart, modeled on
 * drivers/AppleBcmWifi/AppleBcmWifiTelemetry.h (same shape, same registry
 * location, same "never swallow a write failure" rule).
 *
 * WHY THIS EXISTS.
 *
 * AppleDartEvtPrepareHardware returns STATUS_DEVICE_CONFIGURATION_ERROR from
 * five distinct places, and AppleDartClientServerStart from four more.
 * Windows collapses all nine into one devnode problem=10 with one
 * indistinguishable status word, so "ACPI\NTAS0011 is at 0xC0000182" does not
 * identify a single line of code. The driver's only other channel was
 * DART_LOG(), i.e. KdPrintEx -> nt!KdPrintCircularBuffer, which needs either a
 * kernel debugger or a live hypervisor hold to read.
 *
 * This record is the cheap channel: a fixed-width REG_BINARY under the
 * driver's own software key (PLUGPLAY_REGKEY_DRIVER), decodable offline with
 * ABG diagnostics the next time the SSD is mounted on the
 * build host. It carries the failing stage, the per-stage NTSTATUS, the exact
 * portable core status codes (which are far more specific than the NTSTATUS
 * the devnode gets), and the ACPI plan the DRT0 methods actually produced --
 * so a failure can be attributed to firmware, to m1n1, or to this driver
 * without another hardware boot.
 *
 * It is written under PLUGPLAY_REGKEY_DRIVER rather than
 * PLUGPLAY_REGKEY_DEVICE for the reason AppleBcmWifiTelemetry.h documents: the
 * device key is not guaranteed to exist for a devnode that never started.
 */

#define APPLE_DART_TELEMETRY_SIGNATURE UINT32_C(0x54445041) /* "APDT" */
/*
 * Version 2 APPENDS the client-transport block; version 3 APPENDS the
 * request-routing block. Neither moves or removes an existing field. The
 * registry value name is deliberately unchanged so a decoder written against
 * v1 keeps finding the record, and `size` (not the name) is what says how much
 * is there.
 */
#define APPLE_DART_TELEMETRY_VERSION 3u
#define APPLE_DART_TELEMETRY_VALUE L"AppleDartStartTelemetryV1"

/*
 * Explicit success marker for the client provider.
 *
 * Its ABSENCE is the evidence. `provider_ready_marker == 0` with
 * terminal_status == 0 means AppleDart started, published its interface, and
 * still never armed the SID-1 client window -- a state the devnode reports as
 * perfectly healthy (ProblemCode 0, DevNodeStatus 0x0180000A) and which no
 * other channel distinguishes from a fully working provider.
 */
#define APPLE_DART_TELEMETRY_PROVIDER_READY UINT32_C(0x59444552) /* "REDY" */

/*
 * Explicit success marker for the client REQUEST ROUTE.
 *
 * Written only when WdfDeviceConfigureRequestDispatching() accepted the
 * provider's queue as the destination for IRP_MJ_INTERNAL_DEVICE_CONTROL.
 * Zero is the interesting value, and it separates the two states that were
 * indistinguishable in version 2:
 *
 *   client_dispatch_marker == 0 && client_dispatch_status == 0
 *       The route was NEVER CONFIGURED. Every client IOCTL is completed by
 *       the framework with STATUS_INVALID_DEVICE_REQUEST before dispatch.
 *       This is what the 2026-07-31 J414s boot actually was: the queue was
 *       built with WDF_IO_QUEUE_CONFIG_INIT (not the default-queue
 *       initialiser) and nothing called WdfDeviceConfigureRequestDispatching,
 *       so both radios failed on a provider Windows called healthy.
 *   client_dispatch_marker == 0 && client_dispatch_status != 0
 *       The route was attempted and REFUSED; the NTSTATUS says why.
 *   client_dispatch_marker == APPLE_DART_TELEMETRY_DISPATCH_ROUTED
 *       The route exists. A client that still gets 0xC0000010 was refused by
 *       this driver's own code, and client_reject_count says so.
 */
#define APPLE_DART_TELEMETRY_DISPATCH_ROUTED UINT32_C(0x51505344) /* "DSPQ" */

/*
 * Bring-up stage, monotonically increasing along
 * AppleDartEvtPrepareHardware's actual control flow. The LAST stage recorded
 * before a nonzero terminal_status is the stage that refused.
 */
enum apple_dart_stage {
    APPLE_DART_STAGE_NONE = 0,
    APPLE_DART_STAGE_DEVICE_ADD = 1,
    APPLE_DART_STAGE_RESOURCES_INVENTORIED = 2, /* AppleDart.c:949 gate */
    APPLE_DART_STAGE_ACPI_PLAN = 3,             /* AppleDart.c:733 gate */
    APPLE_DART_STAGE_CRS_CROSSCHECK = 4,        /* AppleDart.c:988 gate */
    APPLE_DART_STAGE_APERTURE_MAPPED = 5,
    APPLE_DART_STAGE_CARVEOUT_MAPPED = 6,
    APPLE_DART_STAGE_HANDOFF_VALIDATED = 7,     /* AppleDart.c:1071 gate */
    APPLE_DART_STAGE_INHERITED_DOMAIN = 8,      /* AppleDart.c:1108 gate */
    APPLE_DART_STAGE_PROVIDER_ARMED = 9,        /* ClientServer.c:722/733/743/754 */
    APPLE_DART_STAGE_COMPLETE = 10,
};

#define APPLE_DART_TELEMETRY_FLAG_HIGH_HALVES_PUBLISHED UINT32_C(0x00000001)
#define APPLE_DART_TELEMETRY_FLAG_VALUE_RECONSTRUCTED UINT32_C(0x00000002)
#define APPLE_DART_TELEMETRY_FLAG_CRS_APERTURE_SEEN UINT32_C(0x00000004)
#define APPLE_DART_TELEMETRY_FLAG_INVENTORY_READY UINT32_C(0x00000008)
#define APPLE_DART_TELEMETRY_FLAG_HANDOFF_READY UINT32_C(0x00000010)
#define APPLE_DART_TELEMETRY_FLAG_DOMAIN_READY UINT32_C(0x00000020)
#define APPLE_DART_TELEMETRY_FLAG_HARDWARE_READY UINT32_C(0x00000040)
/*
 * Set when IRP_MJ_INTERNAL_DEVICE_CONTROL is routed to the provider's queue.
 * A new BIT in an existing field moves nothing, so even a decoder built before
 * version 3 -- and the on-target ntasi-diag report, which prints this field
 * first -- shows the routing state in the one line an operator always reads.
 */
#define APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED UINT32_C(0x00000080)

/*
 * Fixed-width REG_BINARY record. 64-bit fields lead so natural alignment
 * inserts no compiler padding; the size assert below is what keeps the offline
 * decoder honest.
 *
 * The *_core_status fields are the portable enumerator values, NOT NTSTATUS:
 *   acpi_core_status       enum ntasi_dart_acpi_status
 *   handoff_core_status    NTASI_DART_WIRELESS_HANDOFF_*
 *   domain_core_status     enum ntasi_dart_t8110_domain_status
 *   table_core_status      enum ntasi_dart_runtime_status
 * They are the whole point of the record: 0xC0000182 says "configuration
 * error", -13 says "descriptor self-CRC32 mismatch".
 */
struct apple_dart_start_telemetry_v1 {
    uint64_t dart_base;         /* composed DRTB/DRTH */
    uint64_t dart_length;       /* DRTL */
    uint64_t reservation_base;  /* composed RSVB/RSVH -- this boot's carveout */
    uint64_t reservation_size;  /* RSVS */
    uint64_t descriptor_l1_physical;
    uint64_t descriptor_msi_l2_physical;
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t flags;
    int32_t terminal_status;      /* what PrepareHardware returned */
    int32_t resources_status;
    int32_t acpi_status;          /* NTSTATUS from the method channel */
    int32_t acpi_core_status;
    int32_t crs_core_status;
    int32_t aperture_map_status;
    int32_t carveout_map_status;
    int32_t handoff_core_status;
    int32_t domain_core_status;
    int32_t table_core_status;
    int32_t provider_status;      /* AppleDartClientServerStart's NTSTATUS */
    uint32_t acpi_eval_version;   /* 1 or 2: which IOCTL generation answered */
    uint32_t memory_resource_count;
    uint32_t interrupt_resource_count;
    uint32_t descriptor_l1_crc32;
    uint32_t descriptor_msi_l2_crc32;
    uint32_t inherited_tcr_sid1;
    uint32_t inherited_ttbr_sid1;
    uint32_t inherited_protect;
    /*
     * ---- Everything below was APPENDED in version 2 (2026-07-31). Every
     * field above keeps the offset it had in version 1, so a v1 decoder still
     * reads a v2 record correctly. APPEND ONLY -- never insert, never
     * reorder, never delete. ----
     *
     * WHY: AppleBcmWifi's DART client acquisition fails with
     * STATUS_INVALID_DEVICE_REQUEST (0xC0000010) while this devnode reports
     * itself completely healthy. The only site in the provider that returns
     * that status is AppleDartClientServer.c's control-code mismatch branch,
     * which also bumps RejectCount -- and RejectCount was invisible from the
     * desktop, so "the server refused it" and "the IRP never reached the
     * server" could not be told apart. They are opposite bugs with opposite
     * fixes. This block separates them at a glance:
     *
     *   client_ioctl_entries == 0 && client_reject_count == 0
     *       The handler was NEVER ENTERED. The IRP was completed by the
     *       framework before dispatch -- i.e. nothing is routing
     *       IRP_MJ_INTERNAL_DEVICE_CONTROL to the provider's queue. Not a
     *       control-code mismatch at all.
     *   client_reject_count > 0 && client_last_ioctl != client_expected_ioctl
     *       A real mismatch. Read the two side by side; that is the point.
     *   client_reject_count > 0 && client_last_ioctl == client_expected_ioctl
     *       The code matched and a LATER validation refused; see
     *       client_last_opcode and the per-RID acquire statuses.
     */
    /* CTL_CODE(FILE_DEVICE_UNKNOWN, NTASI_DART_CLIENT_IOCTL_FUNCTION,
     * METHOD_BUFFERED, FILE_ANY_ACCESS) as this binary computed it. */
    uint32_t client_expected_ioctl;
    /* The last IoControlCode the handler was asked to service, matching or
     * not. Zero means the handler never ran. */
    uint32_t client_last_ioctl;
    /* server->RejectCount: every refusal, all five sites. */
    uint32_t client_reject_count;
    /* Times AppleDartClientEvtInternalIoctl was entered at all. */
    uint32_t client_ioctl_entries;
    /* NTASI_DART_CLIENT_ABI_VERSION this provider was BUILT with. */
    uint32_t client_abi_version;
    /* sizeof the wire structs, so a size-driven refusal is self-evident. */
    uint32_t client_request_size;
    uint32_t client_reply_size;
    /* enum ntasi_dart_client_opcode of the last well-formed request. */
    uint32_t client_last_opcode;
    /*
     * Per-client ACQUIRE outcomes keyed by requester ID. The RIDs are written
     * from the ABI header's own constants rather than transcribed, so a
     * decoder can print "server expected RID 0x100" without this file being a
     * second source of truth for them.
     */
    uint32_t wifi_rid;               /* NTASI_DART_CLIENT_WIFI_RID (0x100) */
    int32_t wifi_acquire_status;     /* enum ntasi_dart_client_status */
    uint32_t wifi_acquire_attempts;
    uint32_t bluetooth_rid;          /* NTASI_DART_CLIENT_BLUETOOTH_RID (0x101) */
    int32_t bluetooth_acquire_status;
    uint32_t bluetooth_acquire_attempts;
    /* APPLE_DART_TELEMETRY_PROVIDER_READY once, and only once, the SID-1
     * client window is armed. Zero is the interesting value. */
    uint32_t provider_ready_marker;
    /* Explicit, so the struct's 8-byte alignment inserts no IMPLICIT tail
     * padding that a decoder would have to guess at. */
    uint32_t reserved2;
    /*
     * ---- Everything below was APPENDED in version 3 (2026-07-31). Every
     * field above keeps the offset it had, so v1 and v2 decoders still read a
     * v3 record correctly. APPEND ONLY. ----
     *
     * WHY: version 2 proved the handler was never entered
     * (client_ioctl_entries == 0, client_reject_count == 0) but could not say
     * WHY, because the record described only what happened INSIDE the handler.
     * "Nothing is routing IRP_MJ_INTERNAL_DEVICE_CONTROL to this queue" and
     * "no client has called yet" produce byte-identical version-2 records, and
     * the first of those was the actual defect: the queue was created with
     * WDF_IO_QUEUE_CONFIG_INIT and never made a dispatch target, so WDF
     * completed every request with STATUS_INVALID_DEVICE_REQUEST before the
     * driver saw it. These two fields make the route itself an observable
     * instead of something inferred from missing counters.
     */
    /* APPLE_DART_TELEMETRY_DISPATCH_ROUTED once, and only once,
     * WdfDeviceConfigureRequestDispatching() has accepted the provider's queue
     * for WdfRequestTypeDeviceControlInternal. Zero is the interesting
     * value. */
    uint32_t client_dispatch_marker;
    /* The NTSTATUS that call returned. Zero WITH a zero marker means it was
     * never made at all -- which is a different bug from a refusal, and the
     * one that shipped. */
    int32_t client_dispatch_status;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
/*
 * Size AND per-field offsets. This project has been burned repeatedly by
 * struct offsets that were assumed rather than checked (see
 * the source-level contract, "Verify struct offsets, not headers"), so every field
 * the offline decoder reads is anchored here rather than trusted to the
 * compiler's layout rules. tests/test_apple_dart_telemetry.py cross-checks
 * these numbers against AppleDartTelemetry.layout.json, which is what the
 * decoder is actually generated from.
 */
#define APPLE_DART_TELEMETRY_ASSERT_OFFSET(_field, _offset)                   \
    _Static_assert(offsetof(struct apple_dart_start_telemetry_v1, _field) ==  \
                       (_offset##u),                                          \
                   "APDT offset moved: " #_field)

_Static_assert(sizeof(struct apple_dart_start_telemetry_v1) == 216u,
               "APDT ABI size changed without a version bump");

/* ---- version 1 fields: these offsets are frozen forever ---- */
APPLE_DART_TELEMETRY_ASSERT_OFFSET(dart_base, 0);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(dart_length, 8);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(reservation_base, 16);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(reservation_size, 24);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(descriptor_l1_physical, 32);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(descriptor_msi_l2_physical, 40);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(signature, 48);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(version, 52);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(size, 56);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(stage, 60);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(flags, 64);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(terminal_status, 68);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(resources_status, 72);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(acpi_status, 76);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(acpi_core_status, 80);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(crs_core_status, 84);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(aperture_map_status, 88);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(carveout_map_status, 92);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(handoff_core_status, 96);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(domain_core_status, 100);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(table_core_status, 104);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(provider_status, 108);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(acpi_eval_version, 112);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(memory_resource_count, 116);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(interrupt_resource_count, 120);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(descriptor_l1_crc32, 124);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(descriptor_msi_l2_crc32, 128);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(inherited_tcr_sid1, 132);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(inherited_ttbr_sid1, 136);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(inherited_protect, 140);

/* ---- version 2 additions ---- */
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_expected_ioctl, 144);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_last_ioctl, 148);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_reject_count, 152);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_ioctl_entries, 156);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_abi_version, 160);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_request_size, 164);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_reply_size, 168);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_last_opcode, 172);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(wifi_rid, 176);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(wifi_acquire_status, 180);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(wifi_acquire_attempts, 184);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(bluetooth_rid, 188);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(bluetooth_acquire_status, 192);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(bluetooth_acquire_attempts, 196);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(provider_ready_marker, 200);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(reserved2, 204);

/* ---- version 3 additions ---- */
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_dispatch_marker, 208);
APPLE_DART_TELEMETRY_ASSERT_OFFSET(client_dispatch_status, 212);
#endif

#endif
