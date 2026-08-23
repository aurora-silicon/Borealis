/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_WIRELESS_HANDOFF_CORE_H
#define NTASI_APPLE_DART_WIRELESS_HANDOFF_CORE_H

/*
 * Discovery/validation for the m1n1 "wireless handoff ABI v2" self-describing
 * descriptor.
 *
 * Background: AppleDart.sys used to hardcode the persistent J414s BCM4388
 * page-table carveout at a fixed physical address
 * (0x10022000000/+0x10000). The current unified m1n1
 * (src/wireless_handoff.c / src/wireless_handoff_abi.{c,h}) allocates that
 * 64-KiB carveout dynamically from the top of memory and writes a
 * self-describing, self-validating 96-byte descriptor into its last 16-KiB
 * page (offset 0xc000) before ever enabling SID 1. That descriptor -- not a
 * hardcoded address -- is the authoritative contract this module consumes.
 *
 * This is a byte-for-byte port of the wire format and CRC32 algorithm in
 * m1n1's src/wireless_handoff_abi.h/.c (MIT-licensed), decoded explicitly
 * field-by-field rather than cast over the mapped MMIO region, so this stays
 * portable/host-testable and endianness-explicit. See
 * drivers/AppleDart/DART_HANDOFF.md for the full contract
 * this validates, including the producer-side (m1n1) requirements.
 *
 * This module only *reads* an already-published region. It performs no MMIO
 * and no writes of any kind; the caller maps the carveout read-only (as
 * AppleDart.c already does). Every rejection is a distinct status code so the
 * caller can log the exact reason instead of a generic failure.
 */

#include <stddef.h>
#include <stdint.h>

/* "NWH2" as a little-endian u32, matching WIRELESS_HANDOFF_V2_SIGNATURE. */
#define NTASI_DART_WIRELESS_HANDOFF_SIGNATURE 0x3248574eu
#define NTASI_DART_WIRELESS_HANDOFF_VERSION 2u
#define NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE 96u
#define NTASI_DART_WIRELESS_HANDOFF_FLAG_INSTALLED 0x00000001u
#define NTASI_DART_WIRELESS_HANDOFF_SID 1u
#define NTASI_DART_WIRELESS_HANDOFF_PAGE_SHIFT 14u

/* Whole-carveout geometry. Matches WIRELESS_HANDOFF_V2_* in m1n1 and
 * APPLE_DART_J414S_PT_CARVEOUT_LENGTH/_PT_L1_OFFSET/_PT_MSI_L2_OFFSET in
 * AppleDart.h. */
#define NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE UINT64_C(0x10000)
#define NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES 0x4000u
#define NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET UINT64_C(0x0000)
#define NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET UINT64_C(0x4000)
#define NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET UINT64_C(0xc000)

enum ntasi_dart_wireless_handoff_status {
    NTASI_DART_WIRELESS_HANDOFF_OK = 0,
    NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT = -80,
    NTASI_DART_WIRELESS_HANDOFF_ERR_ALIGN = -81,
    NTASI_DART_WIRELESS_HANDOFF_ERR_SIGNATURE = -82,
    NTASI_DART_WIRELESS_HANDOFF_ERR_VERSION = -83,
    NTASI_DART_WIRELESS_HANDOFF_ERR_STRUCT_SIZE = -84,
    NTASI_DART_WIRELESS_HANDOFF_ERR_FLAGS = -85,
    NTASI_DART_WIRELESS_HANDOFF_ERR_SID = -86,
    NTASI_DART_WIRELESS_HANDOFF_ERR_PAGE_SHIFT = -87,
    NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVED_FIELD = -88,
    NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_BASE = -89,
    NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_SIZE = -90,
    NTASI_DART_WIRELESS_HANDOFF_ERR_PHYSICAL_TOP = -91,
    NTASI_DART_WIRELESS_HANDOFF_ERR_L1_PHYSICAL = -92,
    NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_PHYSICAL = -93,
    NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_PHYSICAL = -94,
    NTASI_DART_WIRELESS_HANDOFF_ERR_DART_BASE = -95,
    NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC = -96,
    NTASI_DART_WIRELESS_HANDOFF_ERR_L1_CRC = -97,
    NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_CRC = -98,
};

/*
 * Host-friendly decoded form of m1n1's `struct wireless_handoff_descriptor_v2`
 * (96 bytes, little-endian, no padding on the wire). Field order/widths here
 * are for readability only; ntasi_dart_wireless_handoff_decode() reads the
 * wire bytes explicitly at their fixed offsets, so this struct's C layout is
 * never assumed to match the wire layout.
 */
struct ntasi_dart_wireless_handoff_descriptor {
    uint32_t signature;
    uint16_t version;
    uint16_t structure_size;
    uint32_t flags;
    uint16_t sid;
    uint16_t page_shift;
    uint64_t reservation_base;
    uint64_t reservation_size;
    uint64_t guest_memory_top;    /* informational only; not cross-checked */
    uint64_t physical_memory_top;
    uint64_t dart_base;
    uint64_t l1_physical;
    uint64_t msi_l2_physical;
    uint64_t descriptor_physical;
    uint32_t l1_crc32;
    uint32_t msi_l2_crc32;
    uint32_t descriptor_crc32;
    uint32_t reserved;
};

/* Same bit-reversed IEEE 802.3 CRC32 as m1n1's wireless_handoff_v2_crc32():
 * poly 0xedb88320, seed 0xffffffff, complemented result, no lookup table. */
uint32_t ntasi_dart_wireless_handoff_crc32(const uint8_t *data, size_t length);

/*
 * Decode the 96-byte wire descriptor found at `bytes` into `out`. Never
 * fails; every 96-byte input decodes to *some* value, which the caller then
 * validates. `bytes` must point to at least NTASI_DART_WIRELESS_HANDOFF_
 * STRUCT_SIZE readable bytes.
 */
void ntasi_dart_wireless_handoff_decode(
    const uint8_t *bytes,
    struct ntasi_dart_wireless_handoff_descriptor *out);

/*
 * Validate an entire mapped 64-KiB carveout against the wireless handoff ABI
 * v2 contract and return the discovered/validated descriptor in
 * `out_descriptor` (optional).
 *
 * `carveout`          mapped, read-only view of the whole reservation.
 * `carveout_length`   must be exactly NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE.
 * `carveout_physical` the physical base ACPI/PnP assigned to this resource --
 *                      i.e. the *discovered* address, never a hardcoded one.
 * `dart_physical_base` the physical base of the sibling T8110 DART register
 *                      resource, independently discovered by the caller.
 *                      The descriptor's dart_base field must equal this,
 *                      tying the two independently-matched resources
 *                      together.
 *
 * Every field is checked and the first failing field's specific status is
 * returned; the caller is expected to log the returned status. This function
 * performs no writes and touches no hardware register -- it only reads the
 * already-mapped carveout bytes.
 */
int ntasi_dart_wireless_handoff_validate(
    const uint8_t *carveout,
    size_t carveout_length,
    uint64_t carveout_physical,
    uint64_t dart_physical_base,
    struct ntasi_dart_wireless_handoff_descriptor *out_descriptor);

#endif
