/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_CLIENT_ABI_H
#define NTASI_APPLE_DART_CLIENT_ABI_H

/*
 * ============================================================================
 * The single DART client contract for the J414s wireless stack.
 * ============================================================================
 *
 * This header replaces TWO independently-designed, never-implemented client
 * interfaces:
 *
 *   1. drivers/AppleDart/AppleDartWirelessCore.h -- a portable IOVA
 *      accounting core with a four-phase reserve/publish/begin-unmap/
 *      complete-invalidation lifecycle. Host-tested, but never reachable
 *      from AppleDart.sys's WDF path, and with no wire protocol at all.
 *   2. drivers/AppleBcmBluetooth/AppleBcmBluetoothDartCore.h -- a proposed
 *      wire protocol with an invented GUID and invented IOCTL numbers,
 *      explicitly documented as requiring "cross-driver agreement before
 *      [it means] anything on real hardware".
 *
 * Neither was published by AppleDart.sys. This header is the reconciliation,
 * and the reconciliation is deliberately NOT a straight merge of the two.
 *
 * ---------------------------------------------------------------------------
 * Reconciliation decision 1: the provider owns the page tables and the TLB,
 * so map/unmap are single atomic operations across the boundary.
 * ---------------------------------------------------------------------------
 *
 * Design (1) exposed four separate phases because it was written for a caller
 * that publishes its own PTEs. Across a driver boundary that is actively
 * harmful: a client that crashes, is surprise-removed, or simply returns
 * early between "reserve" and "publish" leaves the shared SID-1 domain in a
 * half-published state that no other client can reason about or repair. And
 * only the provider can legally touch the page tables or issue the T8110
 * SID-1 TLB flush in the first place, so the intermediate states are not
 * even observable to a client.
 *
 * Therefore the wire protocol exposes MAP and UNMAP. The provider still
 * drives the full four-phase state machine of design (1) internally
 * (ntasi_dart_wireless_reserve -> publish_mapping -> begin_unmap ->
 * complete_invalidation), so every host-tested invariant in that core stays
 * live and enforced -- it is simply no longer possible for a *client* to
 * observe or get stuck in an intermediate state.
 *
 * ---------------------------------------------------------------------------
 * Reconciliation decision 2: clients learn their IOVA partition from the
 * provider; they never hardcode it.
 * ---------------------------------------------------------------------------
 *
 * Both prior designs hardcoded the partition geometry on both sides
 * (NTASI_DART_WIRELESS_BLUETOOTH_BASE in one, APPLE_BCM_BT_DART_PARTITION_BASE
 * in the other -- two constants for one fact, which is exactly how the two
 * designs drifted). NTASI_DART_CLIENT_OP_ACQUIRE returns the caller's own
 * partition base/length, and NTASI_DART_CLIENT_OP_QUERY_PROVIDER returns the
 * global geometry (page shift, PA width, SID, MSI doorbell IOVA). A client
 * that wants to sanity-check a returned IOVA does so against values the
 * provider told it, not against a constant it compiled in.
 *
 * Clients still validate: a provider bug or a forged reply must not be
 * trusted just because a call "succeeded". See
 * ntasi_dart_client_validate_map_reply().
 *
 * ---------------------------------------------------------------------------
 * Reconciliation decision 3: kernel-only transport.
 * ---------------------------------------------------------------------------
 *
 * Requests travel as IRP_MJ_INTERNAL_DEVICE_CONTROL, never
 * IRP_MJ_DEVICE_CONTROL. Internal IOCTLs cannot be issued from user mode at
 * all, so the "restricted kernel device interface" that
 * drivers/AppleDart/DART_HANDOFF.md asks for is enforced by the I/O
 * manager rather than by an access check this code would have to get right.
 * (The superseded design (2) used WdfIoTargetSendIoctlSynchronously, i.e. a
 * public IOCTL.)
 *
 * ---------------------------------------------------------------------------
 * Reconciliation decision 4: one fixed-size request and one fixed-size reply
 * for every opcode, both carrying an explicit version/size header.
 * ---------------------------------------------------------------------------
 *
 * Per-opcode structs of differing sizes make a length check into a
 * per-opcode table that can silently go wrong. One shape means the provider
 * can reject a malformed request with a single unambiguous comparison before
 * it has to trust any field, and an ABI-version bump is a loud, specific
 * failure instead of a misparse. This is the same discipline the
 * wireless-handoff ABI v2 descriptor uses (see
 * drivers/AppleDart/DART_HANDOFF.md).
 *
 * This file is portable C: no WDK, no NTSTATUS, no MMIO. It is compiled both
 * into the drivers and into the host test suites.
 */

#include <stddef.h>
#include <stdint.h>

/*
 * Interface class GUID {C6282074-5ECC-496C-A111-FB1E6D0C8D10}.
 *
 * Freshly generated for this contract. It deliberately does NOT reuse
 * {C3A2E9F4-6B0D-4E5A-9E3B-6D1B7A2E9F41} from the superseded Bluetooth-only
 * proposal: that GUID was published in a header that shipped in this tree
 * describing a different (four-phase, public-IOCTL) protocol, and silently
 * changing the protocol behind an unchanged GUID is precisely the ABI-drift
 * failure mode this project has been bitten by before. A new GUID means an
 * old client and a new provider cannot find each other at all, which is the
 * correct fail-closed outcome.
 */
#define NTASI_DART_CLIENT_INTERFACE_GUID_INITIALIZER                          \
    { 0xc6282074, 0x5ecc, 0x496c,                                             \
      { 0xa1, 0x11, 0xfb, 0x1e, 0x6d, 0x0c, 0x8d, 0x10 } }

#define NTASI_DART_CLIENT_ABI_VERSION 1u

/*
 * The requester IDs and the shared stream ID, published here so a client never
 * has to reach into AppleDart's private headers (AppleDartWirelessCore.h) for
 * them -- which is how the two designs diverged in the first place.
 *
 * MEASURED: Wi-Fi is bus1:dev0:fn0 and Bluetooth is bus1:dev0:fn1 -- two
 * functions of ONE physical PCIe device, not two endpoints. The T6020 pcie0
 * node's `iommu-map = <0x100 &pcie0_dart_0 1 1>` with
 * `iommu-map-mask = <0xff00>` masks away the device and function bits, so RID
 * 0x100 and RID 0x101 both resolve to stream 1. That is why there is one page
 * table, one TLB, and one provider lock for both radios, and why the split
 * between them is IOVA accounting rather than isolation.
 */
#define NTASI_DART_CLIENT_WIFI_RID 0x100u
#define NTASI_DART_CLIENT_BLUETOOTH_RID 0x101u
#define NTASI_DART_CLIENT_SID 1u

/*
 * IRP_MJ_INTERNAL_DEVICE_CONTROL function code. Chosen inside the
 * vendor-private range (0x800..0xfff) that CTL_CODE reserves for non-Microsoft
 * use. A single function code carries every opcode; the opcode lives in the
 * request header, so adding an operation never needs a new control code and
 * therefore never risks a code collision.
 */
#define NTASI_DART_CLIENT_IOCTL_FUNCTION 0x9c1u

enum ntasi_dart_client_opcode {
    NTASI_DART_CLIENT_OP_QUERY_PROVIDER = 1,
    NTASI_DART_CLIENT_OP_ACQUIRE = 2,
    NTASI_DART_CLIENT_OP_RELEASE = 3,
    NTASI_DART_CLIENT_OP_MAP = 4,
    NTASI_DART_CLIENT_OP_UNMAP = 5,
    NTASI_DART_CLIENT_OP_QUERY_STATS = 6,
    NTASI_DART_CLIENT_OP_MAX = 6,
};

/*
 * MAP permission flags. Bit positions are the DART2/T8110 leaf-PTE protection
 * bits, cited from linux/drivers/iommu/io-pgtable-dart.c:
 *   APPLE_DART2_PTE_PROT_NO_WRITE BIT(2)
 *   APPLE_DART2_PTE_PROT_NO_READ  BIT(3)
 * They do not collide with anything m1n1's encoder sets: m1n1's PTE is
 * bits[51:40] subpage-end, bits[39:10] page offset, bit 0 VALID
 * (the sibling m1n1 fork, src/dart.c wlan_encode_pte / dart_params), so
 * bits 1..3 are free for protection. Default (flags == 0) is read+write,
 * matching m1n1's own mappings exactly.
 *
 * These are passed to the provider, which ORs them into the leaf PTE as
 * `extra_flags`. A client asking for a permission the provider does not
 * recognize is rejected rather than silently granted read+write.
 */
#define NTASI_DART_CLIENT_MAP_FLAG_NO_WRITE 0x00000001u
#define NTASI_DART_CLIENT_MAP_FLAG_NO_READ 0x00000002u
#define NTASI_DART_CLIENT_MAP_FLAG_MASK 0x00000003u

/* Provider capability flags reported by QUERY_PROVIDER. */
#define NTASI_DART_CLIENT_PROVIDER_FLAG_DOMAIN_ADOPTED 0x00000001u
#define NTASI_DART_CLIENT_PROVIDER_FLAG_CLIENT_TABLE_LIVE 0x00000002u

/*
 * Status codes carried in the reply's `core_status`. Negative values in the
 * -40..-51 range are passed straight through from
 * ntasi_dart_wireless_core.h's enum so a client can log the provider's exact
 * internal reason; the codes below are the transport's own.
 */
enum ntasi_dart_client_status {
    NTASI_DART_CLIENT_OK = 0,
    NTASI_DART_CLIENT_ERR_ABI_VERSION = -60,
    NTASI_DART_CLIENT_ERR_SIZE = -61,
    NTASI_DART_CLIENT_ERR_OPCODE = -62,
    NTASI_DART_CLIENT_ERR_RESERVED_FIELD = -63,
    NTASI_DART_CLIENT_ERR_NOT_READY = -64,
    NTASI_DART_CLIENT_ERR_ALIGN = -65,
    NTASI_DART_CLIENT_ERR_PA_WIDTH = -66,
    NTASI_DART_CLIENT_ERR_FLAGS = -67,
    NTASI_DART_CLIENT_ERR_TLB_TIMEOUT = -68,
    NTASI_DART_CLIENT_ERR_PARTITION = -69,
    NTASI_DART_CLIENT_ERR_LENGTH = -70,

    /*
     * The provider-core codes that travel through `core_status` unchanged,
     * NAMED here rather than left as bare integers.
     *
     * They are AppleDartWirelessCore.h's enum, and this file used to carry
     * them only as `case -43:` labels inside a switch -- a second, unnamed
     * source of truth for values a client persists in its telemetry and an
     * offline decoder has to render. Naming them means the decoder's table is
     * generated from a header instead of transcribed, and it means
     * NTASI_DART_CLIENT_ERR_CORE_DUPLICATE reads at a call site as what it
     * actually is: "a client already holds this RID", which is the ONE code
     * that would make a Bluetooth acquire failure a sharing problem rather
     * than a transport problem.
     *
     * A _Static_assert in AppleDart's own build pins these against the core's
     * enum, so the two cannot drift.
     */
    NTASI_DART_CLIENT_ERR_CORE_ARGUMENT = -40,
    NTASI_DART_CLIENT_ERR_CORE_ALIGN = -41,
    NTASI_DART_CLIENT_ERR_CORE_UNSUPPORTED = -42,
    NTASI_DART_CLIENT_ERR_CORE_DUPLICATE = -43,
    NTASI_DART_CLIENT_ERR_CORE_STALE_TOKEN = -44,
    NTASI_DART_CLIENT_ERR_CORE_BUSY = -45,
    NTASI_DART_CLIENT_ERR_CORE_QUOTA = -46,
    NTASI_DART_CLIENT_ERR_CORE_CAPACITY = -47,
    NTASI_DART_CLIENT_ERR_CORE_STALE_HANDLE = -48,
    NTASI_DART_CLIENT_ERR_CORE_OWNER = -49,
    NTASI_DART_CLIENT_ERR_CORE_STATE = -50,
    NTASI_DART_CLIENT_ERR_CORE_TRANSITION = -51,
};

/*
 * ---------------------------------------------------------------------------
 * HOW FAR A CLIENT'S ACQUIRE ACTUALLY GOT
 * ---------------------------------------------------------------------------
 *
 * MEASURED 2026-08-01: AppleBcmBluetooth failed its DART acquire with
 * STATUS_INVALID_DEVICE_REQUEST (0xC0000010) and nothing in either driver's
 * persisted record could say which of three completely different histories
 * that was:
 *
 *   1. the IRP was completed by the FRAMEWORK before the provider's handler
 *      ran, because nothing routes IRP_MJ_INTERNAL_DEVICE_CONTROL to the
 *      provider's queue (the exact defect AppleDart 0.7.0.0 fixed with
 *      WdfDeviceConfigureRequestDispatching);
 *   2. the provider's handler ran and REJECTED the control code;
 *   3. the provider's handler ran, accepted the request, and refused the
 *      operation -- e.g. a duplicate client for the same RID.
 *
 * Only (3) produces a populated reply, and only (3) is a sharing/ordering
 * question. (1) and (2) are transport bugs. Because the client library folds
 * all of them into an NTSTATUS, the three were indistinguishable from the
 * consumer side, and the diagnosis had to be re-derived from the PROVIDER's
 * telemetry every time -- which is unavailable if the provider never started.
 *
 * This enum is the consumer-side answer. It is set at every exit of the client
 * library's open/acquire path, so one byte in a client's own record names the
 * history. It is portable (no NTSTATUS, no WDK) so both drivers, both host
 * test suites and the offline decoders share exactly one definition.
 *
 * APPEND ONLY: the values are persisted in on-disk telemetry records, so an
 * existing code must never be renumbered or reused.
 */
enum ntasi_dart_client_step {
    /* The client library was never entered for this bring-up. */
    NTASI_DART_CLIENT_STEP_NOT_ATTEMPTED = 0,
    /* WdfIoTargetCreate failed; nothing was ever sent. */
    NTASI_DART_CLIENT_STEP_TARGET_CREATE_FAILED = 1,
    /*
     * No instance of the provider's interface class is published. AppleDart
     * either did not start, or started and failed before
     * WdfDeviceCreateDeviceInterface.
     */
    NTASI_DART_CLIENT_STEP_INTERFACE_ABSENT = 2,
    /* The interface was absent and did not arrive within the bounded wait. */
    NTASI_DART_CLIENT_STEP_ARRIVAL_TIMEOUT = 3,
    /* An instance exists but WdfIoTargetOpen on it failed. */
    NTASI_DART_CLIENT_STEP_TARGET_OPEN_FAILED = 4,
    /* The target is open. Anything past here is a real round trip. */
    NTASI_DART_CLIENT_STEP_TARGET_OPEN = 5,
    /*
     * THE ONE THAT MATTERS. The IRP failed in transport: no reply was
     * produced at all. With NTSTATUS 0xC0000010 this means the provider has
     * no dispatch target for IRP_MJ_INTERNAL_DEVICE_CONTROL and WDF completed
     * the request before the provider's handler ran -- NOT that the provider
     * refused anything. A provider that refuses always answers.
     */
    NTASI_DART_CLIENT_STEP_ACQUIRE_TRANSPORT_FAILED = 6,
    /* The IRP succeeded but returned the wrong number of bytes. */
    NTASI_DART_CLIENT_STEP_ACQUIRE_SHORT_REPLY = 7,
    /* A full-size reply came back but failed structural validation. */
    NTASI_DART_CLIENT_STEP_ACQUIRE_MALFORMED_REPLY = 8,
    /*
     * The provider ANSWERED and refused. core_status carries its exact
     * reason, including -43 "duplicate client", which is the only code that
     * would mean a second client for the same RID was rejected.
     */
    NTASI_DART_CLIENT_STEP_ACQUIRE_REFUSED = 9,
    /* Acquire succeeded but the provider's geometry is not this build's. */
    NTASI_DART_CLIENT_STEP_GEOMETRY_MISMATCH = 10,
    /* Acquired: token, partition and geometry all accepted. */
    NTASI_DART_CLIENT_STEP_ACQUIRED = 11,
    NTASI_DART_CLIENT_STEP_MAX = 11,
};

/* Human-readable reason for a step code; never returns NULL. */
const char *ntasi_dart_client_step_text(int step);

/*
 * The T8110 physical-address width on this silicon is 42 bits. This is NOT
 * taken from m1n1, whose T6000/T8110 PTE offset mask is GENMASK(39,10) and so
 * would accept a 44-bit physical address; it is taken from
 * linux/drivers/iommu/io-pgtable-dart.c's APPLE_DART2_PADDR_MASK ==
 * GENMASK_ULL(37,10) with APPLE_DART2_PADDR_SHIFT == 4, i.e. PTE bit 37
 * carries physical bit 41, and it agrees with the pa_width the DART's own
 * PARAMS3 register reports for this part.
 *
 * The two encoders produce identical PTEs for every address below 2^42, so
 * this is a stricter range check rather than a different encoding -- but a
 * check that rejects an out-of-range physical address is exactly what stops a
 * silent high-bit truncation, which is the class of bug this project has hit
 * repeatedly.
 */
#define NTASI_DART_CLIENT_PA_WIDTH 42u
#define NTASI_DART_CLIENT_PA_LIMIT (UINT64_C(1) << NTASI_DART_CLIENT_PA_WIDTH)

/* 16 KiB DART granule (page_shift 14), matching the handoff descriptor. */
#define NTASI_DART_CLIENT_PAGE_SHIFT 14u
#define NTASI_DART_CLIENT_PAGE_SIZE (UINT64_C(1) << NTASI_DART_CLIENT_PAGE_SHIFT)

#pragma pack(push, 1)

struct ntasi_dart_client_header {
    uint32_t abi_version; /* NTASI_DART_CLIENT_ABI_VERSION */
    uint16_t size;        /* sizeof the containing request/reply */
    uint16_t opcode;      /* enum ntasi_dart_client_opcode */
};

struct ntasi_dart_client_request {
    struct ntasi_dart_client_header header;
    uint64_t token;            /* ACQUIRE/QUERY_PROVIDER: must be 0 */
    uint32_t rid;              /* ACQUIRE only, else 0 */
    uint32_t sid;              /* ACQUIRE only, else 0 */
    uint64_t physical_address; /* MAP only, else 0 */
    uint64_t iova;             /* UNMAP only, else 0 */
    uint64_t length;           /* MAP/UNMAP only, else 0 */
    uint32_t flags;            /* MAP only, NTASI_DART_CLIENT_MAP_FLAG_* */
    uint32_t reserved0;        /* must be 0 */
    uint64_t reserved1;        /* must be 0 */
};

struct ntasi_dart_client_reply {
    struct ntasi_dart_client_header header;
    int32_t core_status; /* enum ntasi_dart_client_status or provider core */
    uint32_t reply_flags;

    uint64_t token; /* ACQUIRE */
    uint64_t iova;  /* MAP */
    uint64_t length;

    /* Geometry. ACQUIRE fills the caller's own partition; QUERY_PROVIDER
     * fills the whole shared window. */
    uint64_t partition_base;
    uint64_t partition_length;
    uint64_t msi_doorbell_iova;
    uint32_t page_shift;
    uint32_t pa_width;
    uint32_t provider_sid;
    uint32_t provider_flags;

    /* QUERY_STATS */
    uint64_t reserved_bytes;
    uint64_t published_bytes;
    uint64_t free_bytes;
    uint32_t live_allocations;
    uint32_t reserved0;
};

#pragma pack(pop)

_Static_assert(sizeof(struct ntasi_dart_client_header) == 8,
               "DART client header ABI changed");
_Static_assert(sizeof(struct ntasi_dart_client_request) == 64,
               "DART client request ABI changed");
_Static_assert(sizeof(struct ntasi_dart_client_reply) == 112,
               "DART client reply ABI changed");

/*
 * ---------------------------------------------------------------------------
 * Portable validation, shared by provider and clients
 * ---------------------------------------------------------------------------
 *
 * The provider calls ntasi_dart_client_validate_request() before it trusts
 * any field of an incoming request. Clients call
 * ntasi_dart_client_validate_map_reply() before they program a returned IOVA
 * into a device. Both are pure functions with no I/O, so both are host-tested
 * directly (drivers/AppleDart/tests/AppleDartClientAbiTests.c).
 */

/*
 * Returns NTASI_DART_CLIENT_OK when Request is structurally well formed for
 * its own opcode: correct ABI version and size, a known opcode, all
 * must-be-zero fields actually zero for that opcode, granule-aligned and
 * nonzero lengths where a length is meaningful, and a physical address inside
 * the 42-bit PA window. Does not consult any provider state -- a request that
 * passes this can still be refused for a stale token or an exhausted
 * partition.
 *
 * `request_size` is the byte count the I/O manager actually delivered, which
 * is checked against the header's own claim as well as the struct size, so a
 * truncated buffer can never be read past its end.
 */
int ntasi_dart_client_validate_request(
    const struct ntasi_dart_client_request *request, size_t request_size);

/*
 * Client-side check of a MAP reply against the partition the provider itself
 * reported at ACQUIRE time. Confirms the reply is well formed, that
 * [iova, iova+length) is granule-aligned, nonzero, does not wrap, and lies
 * wholly inside the caller's partition, and that the length matches what was
 * asked for. A provider that returns an IOVA outside the caller's partition
 * is a provider bug or a forgery and must be refused even though the call
 * "succeeded".
 */
int ntasi_dart_client_validate_map_reply(
    const struct ntasi_dart_client_reply *reply, size_t reply_size,
    uint64_t requested_length, uint64_t partition_base,
    uint64_t partition_length);

/* Same structural checks as above without the partition/length coupling,
 * for the replies that do not carry an IOVA. */
int ntasi_dart_client_validate_reply(
    const struct ntasi_dart_client_reply *reply, size_t reply_size,
    uint16_t expected_opcode);

/* Initializes a request to the all-zero, correctly-versioned state for
 * `opcode`. Callers then set only the fields their opcode uses, which keeps
 * the must-be-zero contract satisfied by construction. */
void ntasi_dart_client_request_init(struct ntasi_dart_client_request *request,
                                    uint16_t opcode);

/* Human-readable reason for a status code, for one-line driver logging. */
const char *ntasi_dart_client_status_text(int status);

#endif
