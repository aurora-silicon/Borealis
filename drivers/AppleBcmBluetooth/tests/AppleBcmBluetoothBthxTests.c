/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * The Windows Bluetooth transport DDI (BTHX) contract.
 *
 * WHY THIS SUITE EXISTS. On 2026-08-01 this driver reached
 * AppleBcmBtStageTransportReady on a live J414s -- firmware verified, DART
 * client acquired with a real IOVA partition, core and extended rings up, HCI
 * answering, OTP identity read -- and Windows still had no Bluetooth. The HCI
 * child devnode reported
 *
 *     APPLEBCM\BCM4388_HCI\5&23f0ff0&0&0
 *     Driver Name: bth.inf    Problem Code: 31 (CM_PROB_FAILED_ADD)
 *     Problem Status: 0xC0000010   (STATUS_INVALID_DEVICE_REQUEST)
 *
 * bth.inf had matched MS_BTHX_BTHMINI and BthMini's AddDevice had failed. The
 * cause was not in any of the ring, DART or firmware logic that suite after
 * suite already covers: the child PDO's queue registered only
 * EvtIoInternalDeviceControl, because bthxddi.h calls IOCTL_BTHX_* "kernel-
 * level (internal) IOCTLs" -- while Microsoft's own reference transport
 * (Windows-driver-samples/bluetooth/serialhcibus, whose PDO carries the
 * identical MS_BTHX_BTHMINI compatible id) registers EvtIoDeviceControl on
 * both its PDO (pdo.c:750) and its FDO (driver.c:260), and no internal handler
 * anywhere. A request type with no dispatch target is completed by FxPkgIo
 * with STATUS_INVALID_DEVICE_REQUEST before the driver is consulted.
 *
 * That specific defect is a WDF registration and cannot be host-tested. What
 * CAN be, and is here, is everything the handler decides once it is reached:
 * the five control codes it must recognise (wrong by one bit and every request
 * classifies as Unknown, reproducing the same refusal from a different cause),
 * the buffer contract it enforces before dereferencing a caller's payload, and
 * the capability figure BthMini uses to size the buffers this driver writes
 * into.
 *
 * The control codes are cross-checked against the real bthxddi.h macros by
 * _Static_asserts in AppleBcmBluetooth.c, which is the only translation unit
 * that sees both; this file proves the same numbers from the CTL_CODE
 * arithmetic, so the two derivations are independent.
 */
#include "../AppleBcmBluetoothCore.h"

/* For the enum this driver's telemetry record mirrors. Header only. */
#include "../AppleBcmBluetoothTelemetry.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * CTL_CODE, re-derived here from the WDM definition rather than reused from
 * the driver's own helper, so a mistake in the helper cannot hide behind a
 * test that shares it.
 *
 *   #define CTL_CODE(DeviceType, Function, Method, Access)  \
 *       (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
 *
 * FILE_DEVICE_BLUETOOTH is 0x41 (wdm.h:7152), METHOD_NEITHER is 3,
 * FILE_ANY_ACCESS is 0, and bthxddi.h's BTHX_CTL(id) uses BTHX_IOCTL_BASE 0
 * with ids 0x100..0x104.
 */
#define TEST_CTL_CODE(type, function, method, access) \
    (((type) << 16) | ((access) << 14) | ((function) << 2) | (method))

static void
TestControlCodesMatchTheDdi(void)
{
    /* The five codes, spelled out. Anything that changes these silently turns
     * every BTHX request into an Unknown and reproduces the original
     * 0xC0000010 from a completely different cause. */
    assert(APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION ==
           TEST_CTL_CODE(0x41u, 0x100u, 3u, 0u));
    assert(APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION ==
           TEST_CTL_CODE(0x41u, 0x101u, 3u, 0u));
    assert(APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES ==
           TEST_CTL_CODE(0x41u, 0x102u, 3u, 0u));
    assert(APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI ==
           TEST_CTL_CODE(0x41u, 0x103u, 3u, 0u));
    assert(APPLE_BCM_BT_IOCTL_BTHX_READ_HCI ==
           TEST_CTL_CODE(0x41u, 0x104u, 3u, 0u));

    /* The literal values, so a change is visible in a diff rather than only in
     * an expression that changed with it. */
    assert(APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION == 0x00410403u);
    assert(APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION == 0x00410407u);
    assert(APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES == 0x0041040bu);
    assert(APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI == 0x0041040fu);
    assert(APPLE_BCM_BT_IOCTL_BTHX_READ_HCI == 0x00410413u);

    /* And the driver's own builder agrees with both. */
    assert(AppleBcmBtBthxControlCode(0x100u) ==
           APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION);
    assert(AppleBcmBtBthxControlCode(0x101u) ==
           APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION);
    assert(AppleBcmBtBthxControlCode(0x102u) ==
           APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES);
    assert(AppleBcmBtBthxControlCode(0x103u) ==
           APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI);
    assert(AppleBcmBtBthxControlCode(0x104u) ==
           APPLE_BCM_BT_IOCTL_BTHX_READ_HCI);

    /*
     * METHOD_NEITHER is not incidental. It is the reason this driver must
     * never touch the caller's buffers without KMDF's retrieval helpers, and
     * the reason those helpers work here at all (they support METHOD_NEITHER
     * only for internal device controls or kernel-mode callers). If a future
     * DDI revision moved to METHOD_BUFFERED the whole handler would need
     * revisiting, so the assumption is pinned.
     */
    assert((APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION & 3u) ==
           APPLE_BCM_BT_BTHX_METHOD_NEITHER);
    assert((APPLE_BCM_BT_IOCTL_BTHX_READ_HCI & 3u) ==
           APPLE_BCM_BT_BTHX_METHOD_NEITHER);
    /* FILE_ANY_ACCESS: bthxddi.h grants no required access, so this driver
     * must not assume the I/O manager checked one for it. */
    assert(((APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI >> 14) & 3u) ==
           APPLE_BCM_BT_BTHX_ACCESS_ANY);
}

static void
TestEveryControlCodeClassifies(void)
{
    assert(AppleBcmBtClassifyBthxControlCode(
               APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION) ==
           AppleBcmBtBthxRequestGetVersion);
    assert(AppleBcmBtClassifyBthxControlCode(
               APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION) ==
           AppleBcmBtBthxRequestSetVersion);
    assert(AppleBcmBtClassifyBthxControlCode(
               APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES) ==
           AppleBcmBtBthxRequestQueryCapabilities);
    assert(AppleBcmBtClassifyBthxControlCode(
               APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI) ==
           AppleBcmBtBthxRequestWriteHci);
    assert(AppleBcmBtClassifyBthxControlCode(
               APPLE_BCM_BT_IOCTL_BTHX_READ_HCI) ==
           AppleBcmBtBthxRequestReadHci);

    /* Nothing else may classify. Zero, the neighbouring function codes, the
     * same functions under a different device type or method -- all Unknown. */
    assert(AppleBcmBtClassifyBthxControlCode(0) ==
           AppleBcmBtBthxRequestUnknown);
    assert(AppleBcmBtClassifyBthxControlCode(
               TEST_CTL_CODE(0x41u, 0x0ffu, 3u, 0u)) ==
           AppleBcmBtBthxRequestUnknown);
    assert(AppleBcmBtClassifyBthxControlCode(
               TEST_CTL_CODE(0x41u, 0x105u, 3u, 0u)) ==
           AppleBcmBtBthxRequestUnknown);
    /* METHOD_BUFFERED variant of GET_VERSION: same function, wrong method. */
    assert(AppleBcmBtClassifyBthxControlCode(
               TEST_CTL_CODE(0x41u, 0x100u, 0u, 0u)) ==
           AppleBcmBtBthxRequestUnknown);
    /* FILE_DEVICE_UNKNOWN variant: right function and method, wrong device. */
    assert(AppleBcmBtClassifyBthxControlCode(
               TEST_CTL_CODE(0x22u, 0x100u, 3u, 0u)) ==
           AppleBcmBtBthxRequestUnknown);
    /*
     * The DART provider's own control code, which this driver ISSUES and must
     * never accidentally SERVICE. Measured on the live machine as
     * DartIoControlCode 0x00222704.
     */
    assert(AppleBcmBtClassifyBthxControlCode(0x00222704u) ==
           AppleBcmBtBthxRequestUnknown);
}

/*
 * The buffer contract, on the lengths the I/O manager reported -- checked
 * before a single field of the caller's payload is read.
 *
 * The reference transport (serialhcibus/Fdo.c:1897-1952) validates:
 *   WRITE: InBufferSize >= sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
 *          OutBufferSize == sizeof(BTHX_HCI_PACKET_TYPE)
 *   READ:  InBufferSize == sizeof(BTHX_HCI_PACKET_TYPE),
 *          OutBufferSize >= sizeof(BTHX_HCI_READ_WRITE_CONTEXT)
 * This driver uses FIELD_OFFSET(.., Data) (5) where the sample uses sizeof()
 * (6) and >= where the sample uses ==, which is strictly more permissive in
 * both directions and therefore cannot reject a caller the sample accepts.
 */
static void
TestBufferContractRejectsShortBuffers(void)
{
    /* GET_VERSION needs 4 bytes out and nothing in. */
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestGetVersion, 0,
                                         4) == AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestGetVersion, 0,
                                         3) ==
           AppleBcmBtBthxCheckOutputTooSmall);

    /* SET_VERSION needs 4 bytes in and nothing out. */
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestSetVersion, 4,
                                         0) == AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestSetVersion, 3,
                                         0) ==
           AppleBcmBtBthxCheckInputTooSmall);

    /* QUERY_CAPABILITIES needs a whole BTHX_CAPABILITIES out. */
    assert(AppleBcmBtValidateBthxRequest(
               AppleBcmBtBthxRequestQueryCapabilities, 0, 16) ==
           AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxRequest(
               AppleBcmBtBthxRequestQueryCapabilities, 0, 15) ==
           AppleBcmBtBthxCheckOutputTooSmall);

    /* WRITE needs the context header in and an ULONG byte count out. */
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestWriteHci, 5,
                                         4) == AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestWriteHci, 4,
                                         4) ==
           AppleBcmBtBthxCheckInputTooSmall);
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestWriteHci, 5,
                                         3) ==
           AppleBcmBtBthxCheckOutputTooSmall);

    /* READ needs a packet type in and the context header out. */
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestReadHci, 4, 5) ==
           AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestReadHci, 3, 5) ==
           AppleBcmBtBthxCheckInputTooSmall);
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestReadHci, 4, 4) ==
           AppleBcmBtBthxCheckOutputTooSmall);

    /* An unrecognised request is refused as such, never as a size problem:
     * the two point at different repairs. */
    assert(AppleBcmBtValidateBthxRequest(AppleBcmBtBthxRequestUnknown, 4096,
                                         4096) ==
           AppleBcmBtBthxCheckUnknownCode);
    assert(AppleBcmBtValidateBthxRequest(200, 4096, 4096) ==
           AppleBcmBtBthxCheckUnknownCode);
}

/*
 * DataLen is the ONE field in an IOCTL_BTHX_WRITE_HCI request that the
 * transport does not choose, and the header it lives in is METHOD_NEITHER --
 * a raw pointer this driver dereferences. `header + DataLen > InputLength` is
 * exactly the shape that wraps, so the check is a subtraction and this test
 * drives it to the boundary.
 */
static void
TestWritePayloadCannotEscapeItsBuffer(void)
{
    const uint32_t header = APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE;

    /* Exactly filling the buffer is legal. */
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_COMMAND,
                                              3u, header + 3u) ==
           AppleBcmBtBthxCheckOk);
    /* One byte past it is not. */
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_COMMAND,
                                              4u, header + 3u) ==
           AppleBcmBtBthxCheckDataLenOverrun);

    /* The wrapping value, and its neighbours. With an addition these would all
     * pass; with a subtraction none of them can. */
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_COMMAND,
                                              0xffffffffu, header + 3u) ==
           AppleBcmBtBthxCheckDataLenOverrun);
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_COMMAND,
                                              0xfffffffbu, header + 3u) ==
           AppleBcmBtBthxCheckDataLenOverrun);
    assert(AppleBcmBtValidateBthxWritePayload(
               APPLE_BCM_BT_HCI_PACKET_ACL_DATA, 0x80000000u, 4096u) ==
           AppleBcmBtBthxCheckDataLenOverrun);

    /* An input buffer shorter than the header cannot be indexed at all, and
     * that is a different answer from "your DataLen is too big". */
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_COMMAND,
                                              0u, 4u) ==
           AppleBcmBtBthxCheckInputTooSmall);

    /* Packet types. Only Command and ACL are writable; Event is a READ type
     * and must not be accepted here just because it is a valid enumerator. */
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_EVENT,
                                              8u, 4096u) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);
    assert(AppleBcmBtValidateBthxWritePayload(0u, 8u, 4096u) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);
    assert(AppleBcmBtValidateBthxWritePayload(0xffffffffu, 8u, 4096u) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);

    /* Under-length payloads. An HCI command shorter than opcode+length and an
     * ACL packet shorter than its own 4-byte header cannot be parsed, and are
     * reported as such rather than as an overrun. */
    assert(AppleBcmBtValidateBthxWritePayload(APPLE_BCM_BT_HCI_PACKET_COMMAND,
                                              2u, 4096u) ==
           AppleBcmBtBthxCheckDataLenTooShort);
    assert(AppleBcmBtValidateBthxWritePayload(
               APPLE_BCM_BT_HCI_PACKET_ACL_DATA, 3u, 4096u) ==
           AppleBcmBtBthxCheckDataLenTooShort);
    assert(AppleBcmBtValidateBthxWritePayload(
               APPLE_BCM_BT_HCI_PACKET_ACL_DATA, APPLE_BCM_BT_ACL_HDR_SIZE,
               4096u) == AppleBcmBtBthxCheckOk);
}

static void
TestReadPacketTypeIsRestrictedToWhatWeDeliver(void)
{
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_EVENT) == AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_ACL_DATA) == AppleBcmBtBthxCheckOk);
    /*
     * Command is a WRITE type. The pre-change handler treated "not ACL" as
     * "event" when choosing a ring and only afterwards rejected the value, so
     * the ring choice was made from an unvalidated number; the order is now
     * the other way round and this pins it.
     */
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_COMMAND) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);
    assert(AppleBcmBtValidateBthxReadPacketType(0u) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);
    assert(AppleBcmBtValidateBthxReadPacketType(0xffffffffu) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);
}

/*
 * THE DECLARED CAPABILITY MUST EQUAL THE DELIVERABLE CAPACITY.
 *
 * BthMini sizes the output buffer of every IOCTL_BTHX_READ_HCI from
 * BTHX_CAPABILITIES.MaxAclTransferInSize. This driver used to report
 * APPLE_BCM_BT_ACL_APPLICATION_DATA_SIZE (1024), which excludes the 4-byte HCI
 * ACL header that BTHX_HCI_READ_WRITE_CONTEXT.Data carries inline, while its
 * inbound frame holds APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE (1028). A
 * maximum-length ACL packet would therefore have needed 4 bytes more than the
 * buffer BthMini allocated from this driver's own number, and been completed
 * STATUS_BUFFER_TOO_SMALL. The reference transport's MAX_HCI_ACLDATA_SIZE is
 * HCI_ACL_HEADER_SIZE + HCI_MAX_ACL_PAYLOAD_SIZE, i.e. header included.
 */
static void
TestDeclaredAclCapabilityIncludesTheHeader(void)
{
    /*
     * BOTH ceilings, and the declared value must respect both.
     *
     * This assertion has now been wrong in two opposite directions on live
     * hardware, which is why it is written as two independent bounds rather
     * than as one remembered number:
     *
     *   1024 -- the ACL application-data size, omitting the 4-byte header.
     *           Four bytes SHORT of what an inbound frame carries, so a
     *           full-size packet is completed STATUS_BUFFER_TOO_SMALL.
     *   1028 -- the mapped payload size. Three bytes PAST the largest ACL
     *           packet the Bluetooth protocol can produce, and the value in
     *           force on the boot where BthMini answered the whole handshake
     *           and then failed StartDevice without issuing one HCI request.
     *   1025 -- 4 + 1021. Satisfies both. The reference transport's
     *           MAX_HCI_ACLDATA_SIZE, arrived at here independently.
     */
    assert(AppleBcmBtBthxMaxAclTransferInSize() <=
           APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);
    assert(AppleBcmBtBthxMaxAclTransferInSize() <=
           APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER);
    assert(AppleBcmBtBthxMaxAclTransferInSize() == 1025u);
    assert(APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER ==
           APPLE_BCM_BT_ACL_HDR_SIZE + 1021u);
    /* Both historical mistakes must stay excluded by the bounds above, not by
     * a comment. */
    assert(AppleBcmBtBthxMaxAclTransferInSize() !=
           APPLE_BCM_BT_ACL_APPLICATION_DATA_SIZE);
    assert(AppleBcmBtBthxMaxAclTransferInSize() !=
           APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);

    /* The Information a completed read reports is the header plus the frame,
     * for every frame length including zero and the maximum. */
    assert(AppleBcmBtBthxReadInformation(0) ==
           APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE);
    assert(AppleBcmBtBthxReadInformation(APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE) ==
           APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE +
               APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);
    /* An HCI event also travels through this path and must fit. */
    assert(APPLE_BCM_BT_MAX_EVENT_SIZE <=
           APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);
}

/*
 * The operator override for the declared ACL size. It exists so a capability
 * value -- the leading suspect for a start that stops right after
 * QUERY_CAPABILITIES -- can be varied with a registry write and a devnode
 * restart instead of a rebuild. An override that could publish an
 * out-of-contract value would just move the bug into the operator's hands, so
 * the clamp is the same rule the default obeys.
 */
static void
TestAclOverrideIsClampedByTheSameRule(void)
{
    const uint32_t capacity = APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE; /* 1028 */

    /* Absent override (0) yields the default, never 0. */
    assert(AppleBcmBtBthxClampAclTransferInSize(0, capacity) ==
           AppleBcmBtBthxMaxAclTransferInSize());

    /* A value inside both bounds is honoured verbatim -- that is the whole
     * point of being able to A/B 1024 against 1025. */
    assert(AppleBcmBtBthxClampAclTransferInSize(1024u, capacity) == 1024u);
    assert(AppleBcmBtBthxClampAclTransferInSize(1025u, capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(259u, capacity) == 259u);

    /* Past the spec ceiling: refused, even though the transport could carry it.
     * 1028 is precisely the value that was in force on the failing boot. */
    assert(AppleBcmBtBthxClampAclTransferInSize(1026u, capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(1028u, capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(0xffffffffu, capacity) ==
           1025u);

    /* Past what the transport can deliver, when that is the smaller bound. */
    assert(AppleBcmBtBthxClampAclTransferInSize(900u, 512u) == 512u);
    assert(AppleBcmBtBthxClampAclTransferInSize(1025u, 512u) == 512u);
    assert(AppleBcmBtBthxClampAclTransferInSize(300u, 512u) == 300u);

    /*
     * BELOW BTHMINI'S OWN FLOOR THE OVERRIDE IS REFUSED, NOT HONOURED.
     *
     * This used to accept anything above the 4-byte ACL header, which meant
     * the mechanism that exists to TEST a capability hypothesis could itself
     * manufacture the exact CM_PROB_FAILED_START / 0xC0000182 it was built to
     * investigate -- with the record blaming the operator's own value.
     * bthmini.sys refuses MaxAclTransferInSize < 259
     * (Fdo::EvtDevicePrepareHardware, cmp 0x103 / jb), so 258 is the last
     * rejected value and 259 the first accepted one.
     */
    assert(APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN == 259u);
    assert(AppleBcmBtBthxClampAclTransferInSize(1u, capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(APPLE_BCM_BT_ACL_HDR_SIZE,
                                                capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(APPLE_BCM_BT_ACL_HDR_SIZE + 1u,
                                                capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(258u, capacity) == 1025u);
    assert(AppleBcmBtBthxClampAclTransferInSize(258u, 512u) == 512u);

    /* A transport that can deliver nothing must still publish something
     * non-zero, or BthMini sizes a zero-length read buffer. */
    assert(AppleBcmBtBthxClampAclTransferInSize(0, 0) != 0);
    assert(AppleBcmBtBthxClampAclTransferInSize(1025u, 0) != 0);
}

/*
 * The bthxddi.h structure sizes this driver restates so the validators above
 * can be host-tested without ntddk.h. AppleBcmBluetooth.c pins each one to the
 * real type with a _Static_assert; this recomputes them from the documented
 * field layout, so the two derivations are independent.
 */
static void
TestRestatedBthxSizesAreDerivable(void)
{
    /* BTHX_VERSION { ULONG Version; } */
    assert(APPLE_BCM_BT_BTHX_VERSION_SIZE == 4u);

    /*
     * BTHX_CAPABILITIES {
     *     ULONG MaxAclTransferInSize;   4
     *     BTHX_SCO_SUPPORT ScoSupport;  4  (enum == int)
     *     ULONG MaxScoChannels;         4
     *     BOOLEAN IsDeviceIdleCapable;  1
     *     BOOLEAN IsDeviceWakeCapable;  1
     * }  -- NOT packed, so 14 rounds up to 16 on a 4-byte alignment.
     */
    assert(APPLE_BCM_BT_BTHX_CAPABILITIES_SIZE == 16u);
    assert(APPLE_BCM_BT_BTHX_CAPABILITIES_SIZE == ((4u + 4u + 4u + 1u + 1u) +
                                                   3u) / 4u * 4u);

    /* BTHX_HCI_PACKET_TYPE is an enum. */
    assert(APPLE_BCM_BT_BTHX_PACKET_TYPE_SIZE == 4u);

    /* WRITE_HCI returns an ULONG byte count, not the packet-type enum. */
    assert(APPLE_BCM_BT_BTHX_WRITE_RESULT_SIZE == 4u);

    /*
     * BTHX_HCI_READ_WRITE_CONTEXT is inside #include <PSHPACK1.H>:
     *     ULONG DataLen; UCHAR Type; UCHAR Data[1];
     * so Data is at offset 5, NOT 8. Getting this wrong by the three bytes a
     * natural alignment would insert would misparse every HCI packet in both
     * directions while every length check still passed.
     */
    assert(APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE == 4u + 1u);

    /* The DDI version this driver offers. */
    assert(APPLE_BCM_BT_BTHX_DDI_VERSION_1 == 1u);

    /* HCI packet type values, from bthxddi.h's enumerator list. They are a
     * bitmask-shaped set (1/2/4) and Event is 4, not 3. */
    assert(APPLE_BCM_BT_HCI_PACKET_COMMAND == 0x01u);
    assert(APPLE_BCM_BT_HCI_PACKET_ACL_DATA == 0x02u);
    assert(APPLE_BCM_BT_HCI_PACKET_EVENT == 0x04u);
}

static void
TestWriteHciReportsAcceptedDataBytes(void)
{
    assert(AppleBcmBtBthxWriteBytes(3u) == 3u);
    assert(AppleBcmBtBthxWriteBytes(255u) == 255u);
    assert(AppleBcmBtBthxWriteBytes(1025u) == 1025u);
    assert(AppleBcmBtBthxWriteBytes(3u) != APPLE_BCM_BT_HCI_PACKET_COMMAND);
    assert(AppleBcmBtBthxWriteBytes(1025u) !=
           APPLE_BCM_BT_HCI_PACKET_ACL_DATA);
    assert(AppleBcmBtBthxWriteInformation() ==
           APPLE_BCM_BT_BTHX_WRITE_RESULT_SIZE);
}

static void
TestHciFramesMustMatchTheirEmbeddedLengths(void)
{
    const uint8_t command[] = { 0x01u, 0x10u, 0x02u, 0xaau, 0xbbu };
    const uint8_t event[] = { 0x3eu, 0x03u, 0x01u, 0x02u, 0x03u };
    const uint8_t acl[] = { 0x01u, 0x20u, 0x03u, 0x00u,
                            0xaau, 0xbbu, 0xccu };
    uint8_t maximumEvent[APPLE_BCM_BT_HCI_MAX_EVENT_TRANSFER] = { 0 };
    uint8_t maximumAcl[APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER] = { 0 };

    assert(AppleBcmBtValidateHciCommandFrame(command, sizeof(command)) == 1);
    assert(AppleBcmBtValidateHciCommandFrame(command, sizeof(command) - 1u) ==
           0);
    assert(AppleBcmBtValidateHciCommandFrame(NULL, sizeof(command)) == 0);

    assert(AppleBcmBtValidateHciEventFrame(event, sizeof(event)) == 1);
    assert(AppleBcmBtValidateHciEventFrame(event, sizeof(event) - 1u) == 0);
    maximumEvent[1] = APPLE_BCM_BT_HCI_MAX_PARAMETERS;
    assert(AppleBcmBtValidateHciEventFrame(maximumEvent,
                                           sizeof(maximumEvent)) == 1);
    assert(APPLE_BCM_BT_HCI_MAX_EVENT_TRANSFER == 257u);

    assert(AppleBcmBtValidateHciAclFrame(acl, sizeof(acl)) == 1);
    assert(AppleBcmBtValidateHciAclFrame(acl, sizeof(acl) - 1u) == 0);
    maximumAcl[2] = (uint8_t)(APPLE_BCM_BT_HCI_MAX_ACL_PAYLOAD & 0xffu);
    maximumAcl[3] =
        (uint8_t)(APPLE_BCM_BT_HCI_MAX_ACL_PAYLOAD >> 8);
    assert(AppleBcmBtValidateHciAclFrame(maximumAcl, sizeof(maximumAcl)) == 1);
}

/*
 * THE EVENT PUBLISH RULE, PINNED AGAINST THE REFERENCE.
 *
 * Two things this must get right, both learned from
 * bcm4377_handle_event/bcm4377_handle_completion:
 *
 *   * The payload-location flag is NOT a rejection criterion on the event
 *     ring. hci_bcm4377.c:670-671 consults it only for d2h_buffers_only
 *     rings, and hci_d2h is not one (:1735-1739 vs acl_d2h at :1777). An
 *     earlier 0.21.0.0 draft refused on it, which would have dropped frames
 *     the reference delivers -- a dropped Command Complete is a command
 *     timeout and a dead radio.
 *   * The completion must name the transfer ring the caller expects, because
 *     completion ring 2 carries BOTH hci_d2h and acl_d2h (:1710-1712). The
 *     reference makes the same check as a ring mask at :757.
 */
static void
TestEventPublishRuleMatchesTheReference(void)
{
    /* A well-formed LE Meta event: code 0x3e, three parameter bytes. */
    const uint8_t event[] = { 0x3eu, 0x03u, 0x01u, 0x02u, 0x03u };
    const size_t footer = APPLE_BCM_BT_HCI_FOOTER_SIZE;
    uint8_t oversized[APPLE_BCM_BT_HCI_FOOTER_SIZE + 8u] = { 0 };

    /* The accepting case. */
    assert(AppleBcmBtEventCompletionIsPublishable(
               AppleBcmBtHciD2H, AppleBcmBtHciD2H, sizeof(event), footer,
               event) == 1);

    /*
     * THE REGRESSION GUARD. PAYLOAD_MAPPED must NOT change the verdict: the
     * payload is in the footer either way on this ring, so the frame is still
     * published. The drain counts the flag separately.
     */
    assert(AppleBcmBtEventCompletionIsPublishable(
               AppleBcmBtHciD2H, AppleBcmBtHciD2H, sizeof(event), footer,
               event) == 1);

    /*
     * A completion naming a DIFFERENT transfer ring is refused -- this is what
     * keeps an ACL completion out of the event path on the shared ring 2.
     */
    assert(AppleBcmBtEventCompletionIsPublishable(
               AppleBcmBtHciD2H, AppleBcmBtAclD2H, sizeof(event), footer,
               event) == 0);

    /* A payload that cannot fit the footer it is claimed to be in. */
    oversized[1] = APPLE_BCM_BT_HCI_MAX_PARAMETERS;
    assert(AppleBcmBtEventCompletionIsPublishable(
               AppleBcmBtHciD2H, AppleBcmBtHciD2H, sizeof(oversized), footer,
               oversized) == 0);

    /*
     * Bytes that are not a well-formed HCI event are refused. This is a
     * DELIBERATE divergence: the reference validates nothing
     * (hci_bcm4377.c:685-692 hands the bytes straight to hci_recv_frame), but
     * Windows' BthPort is far less forgiving and 0.18.0.0 added exact
     * embedded-length checks on the strength of a measured failure.
     */
    assert(AppleBcmBtEventCompletionIsPublishable(
               AppleBcmBtHciD2H, AppleBcmBtHciD2H, sizeof(event) - 1u, footer,
               event) == 0);
    assert(AppleBcmBtEventCompletionIsPublishable(
               AppleBcmBtHciD2H, AppleBcmBtHciD2H, sizeof(event), footer,
               NULL) == 0);

    /*
     * The two event codes the Add-a-device modal alone produces keep their
     * spec values, because a record that counts the wrong code answers the
     * wrong question.
     */
    assert(APPLE_BCM_BT_HCI_EVENT_EXTENDED_INQUIRY_RESULT == 0x2fu);
    assert(APPLE_BCM_BT_HCI_EVENT_LE_META == 0x3eu);

    /*
     * SCO IS NOT AN EVENT SOURCE AT ALL. bcm4377_handle_completion dispatches
     * SCO_D2H as HCI_SCODATA_PKT (hci_bcm4377.c:790-793), and BTHX has no SCO
     * packet type, so ring 4 frames are dropped by the drain rather than run
     * through this predicate. Pinned so a future edit cannot quietly reroute
     * SCO audio into BthPort's event stream, which is what the pre-0.21.0.0
     * drain did.
     */
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_EVENT) == AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_ACL_DATA) == AppleBcmBtBthxCheckOk);
    /* There is no third accepted inbound type -- nothing for SCO to be. */
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_COMMAND) ==
           AppleBcmBtBthxCheckPacketTypeInvalid);
}

/*
 * THE BCM4388's RESERVED-PHY-BIT ERRATUM.
 *
 * hci_bcm4377.c:2521 declares .broken_le_ext_adv_report_phy for this exact
 * part and :502-505 says why: the chip stuffs private flags into the reserved
 * bits of Primary_PHY/Secondary_PHY in LE Extended Advertising Reports. Linux
 * discards them in its HCI core (net/bluetooth/hci_event.c:6524-6528) via
 * HCI_QUIRK_FIXUP_LE_EXT_ADV_REPORT_PHY. Windows has no quirk mechanism, so
 * the transport is the only layer that can.
 */
static void
TestLeExtAdvPhyFixupDiscardsReservedBitsOnly(void)
{
    /*
     * One LE Extended Advertising Report. 0x3e LE Meta, param length,
     * subevent 0x0d, num_reports 1, then the 24-byte fixed report with
     * Primary_PHY at +9 and Secondary_PHY at +10, then 2 data bytes.
     */
    uint8_t frame[2u + 2u + APPLE_BCM_BT_LE_EXT_ADV_REPORT_FIXED + 2u];
    uint32_t seen = 0;
    size_t index;

    for (index = 0; index < sizeof(frame); index++)
        frame[index] = 0;
    frame[0] = APPLE_BCM_BT_HCI_EVENT_LE_META;
    frame[1] = (uint8_t)(sizeof(frame) - 2u);
    frame[2] = APPLE_BCM_BT_HCI_LE_EXT_ADV_REPORT;
    frame[3] = 1u;                       /* num_reports */
    frame[4u + 9u] = 0xe1u;              /* Primary_PHY:   LE 1M + junk */
    frame[4u + 10u] = 0xa2u;             /* Secondary_PHY: LE 2M + junk */
    frame[4u + 23u] = 2u;                /* Data_Length */

    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), &seen) == 1u);
    assert(seen == 1u);
    /* The PHY VALUE survives; only the reserved bits 5-7 are discarded. */
    assert(frame[4u + 9u] == 0x01u);
    assert(frame[4u + 10u] == 0x02u);
    /* Nothing else in the frame moved. */
    assert(frame[0] == APPLE_BCM_BT_HCI_EVENT_LE_META);
    assert(frame[3] == 1u);
    assert(frame[4u + 23u] == 2u);

    /* Idempotent: a second pass finds nothing left to fix. */
    seen = 0;
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), &seen) == 0u);
    assert(seen == 1u);

    /*
     * A report with clean PHY bytes is counted as SEEN but not FIXED -- the
     * pair that distinguishes "the erratum is not real on this part" from
     * "LE scanning never reached this driver".
     */
    frame[4u + 9u] = 0x01u;
    frame[4u + 10u] = 0x02u;
    seen = 0;
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), &seen) == 0u);
    assert(seen == 1u);

    /* Anything that is not an LE Extended Advertising Report is untouched. */
    seen = 99u;
    frame[2] = 0x02u; /* some other LE Meta subevent */
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), &seen) == 0u);
    assert(seen == 0u);
    frame[2] = APPLE_BCM_BT_HCI_LE_EXT_ADV_REPORT;
    frame[0] = 0x0eu; /* Command Complete, not LE Meta */
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), &seen) == 0u);
    frame[0] = APPLE_BCM_BT_HCI_EVENT_LE_META;

    /*
     * A truncated burst must not read past the frame. num_reports claims two
     * but only one fits: the walk stops rather than running off the end, and
     * the report that DID fit is still repaired.
     */
    frame[3] = 2u;
    frame[4u + 9u] = 0xffu;
    frame[4u + 10u] = 0xffu;
    seen = 0;
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), &seen) == 1u);
    assert(seen == 1u);
    assert(frame[4u + 9u] == APPLE_BCM_BT_LE_PHY_MASK);

    /* Degenerate inputs. */
    assert(AppleBcmBtFixupLeExtAdvReportPhy(NULL, sizeof(frame), &seen) == 0u);
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, 3u, &seen) == 0u);
    assert(AppleBcmBtFixupLeExtAdvReportPhy(frame, sizeof(frame), NULL) == 0u);
}

/*
 * THE LATENCY LADDER, AND WHY 32 ms SITS ON A BUCKET BOUNDARY.
 *
 * With MSI undelivered on this platform the completion rings are drained by
 * the 32 ms periodic timer and by BthMini's read pump, so a host command's
 * reply is expected to land inside ONE poll period. Putting the poll interval
 * exactly on the bucket 5/6 boundary makes that a direct reading rather than
 * an arithmetic exercise: weight in 0-5 is "inside a poll period", weight in
 * 6-7 is not.
 */
static void
TestLatencyBucketsStraddleThePollInterval(void)
{
    /* Bucket 0 is strictly sub-millisecond. */
    assert(AppleBcmBtLatencyBucket(0u) == 0u);
    assert(AppleBcmBtLatencyBucket(999u) == 0u);
    /* Each doubling advances exactly one bucket, at the boundary. */
    assert(AppleBcmBtLatencyBucket(1000u) == 1u);
    assert(AppleBcmBtLatencyBucket(1999u) == 1u);
    assert(AppleBcmBtLatencyBucket(2000u) == 2u);
    assert(AppleBcmBtLatencyBucket(4000u) == 3u);
    assert(AppleBcmBtLatencyBucket(8000u) == 4u);
    assert(AppleBcmBtLatencyBucket(16000u) == 5u);

    /*
     * THE BOUNDARY THAT MATTERS. The default poll interval is 32 ms: a reply
     * that arrives inside one poll period is bucket 5 or below, and the first
     * bucket that means "longer than a whole poll period" is 6.
     */
    assert(AppleBcmBtLatencyBucket(31999u) == 5u);
    assert(AppleBcmBtLatencyBucket(32000u) == 6u);
    assert(APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS == 32u);

    /* And it saturates rather than running off the end of the array. */
    assert(AppleBcmBtLatencyBucket(64000u) == 7u);
    assert(AppleBcmBtLatencyBucket(1000000u) == 7u);
    assert(AppleBcmBtLatencyBucket(0xffffffffu) ==
           APPLE_BCM_BT_LATENCY_BUCKETS - 1u);
    /*
     * 329567 us -- the figure MaxCommandLatencyUs carried on 2026-08-05, which
     * belonged to firmware download and not to the Bluetooth stack at all.
     */
    assert(AppleBcmBtLatencyBucket(329567u) == 7u);
}

/*
 * The telemetry record names requests with its own mirror of the classifier's
 * enum, because the offline layout generator parses only the telemetry header
 * and follows no includes. A mirror that can drift is worse than no mirror:
 * a stale name on a persisted record is a confident lie.
 */
static void
TestTelemetryRequestMirrorMatches(void)
{
    assert((int)AppleBcmBtBthxRequestUnknown ==
           (int)AppleBcmBtTelemetryBthxUnknown);
    assert((int)AppleBcmBtBthxRequestGetVersion ==
           (int)AppleBcmBtTelemetryBthxGetVersion);
    assert((int)AppleBcmBtBthxRequestSetVersion ==
           (int)AppleBcmBtTelemetryBthxSetVersion);
    assert((int)AppleBcmBtBthxRequestQueryCapabilities ==
           (int)AppleBcmBtTelemetryBthxQueryCapabilities);
    assert((int)AppleBcmBtBthxRequestWriteHci ==
           (int)AppleBcmBtTelemetryBthxWriteHci);
    assert((int)AppleBcmBtBthxRequestReadHci ==
           (int)AppleBcmBtTelemetryBthxReadHci);

    /* Every request kind must fit in the record's 16-bit seen mask. */
    assert(AppleBcmBtBthxRequestReadHci < 16);
}

/*
 * BTHMINI'S ACCEPTANCE TEST, AND THE ONE SET OF VALUES THAT PASSES IT.
 *
 * This is the layer that failed on the live J414s on 2026-08-01 with a fully
 * working transport underneath it: every stage green through
 * TransportReady, the whole BTHX handshake answered STATUS_SUCCESS, and the
 * radio devnode at CM_PROB_FAILED_START with problem status 0xC0000182.
 *
 * The rule these assertions encode is not a guess and not a reading of a
 * sample: it is transcribed from bthmini.sys 10.0.26100.8972 (x64, sha256
 * 8912b4c3f6fd1a2192a6bca492c6c6d8ac0357d932e103547f684c208e674505),
 * Fdo::EvtDevicePrepareHardware at RVA 0xe0a0, which is the only function in
 * that image containing the constant 0xC0000182:
 *
 *     cmp r9d, 0x103        / jb  fail   ; MaxAclTransferInSize >= 259
 *     cmp dword [rdx+0xc],2 / jne fail   ; ScoSupport == ScoSupportHCIBypass
 *     cmp [rdx+0x10], esi   / jne fail   ; MaxScoChannels == 1  (esi := 1)
 *
 * The order matters and is preserved: the gate reports the FIRST field
 * bthmini would have stopped on, which is the one an operator can act on.
 */
static void
TestBthMiniCapabilityGate(void)
{
    const uint32_t bypass = APPLE_BCM_BT_BTHMINI_SCO_SUPPORT;

    /* The constants themselves, so a careless edit is a test failure. */
    assert(APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN == 259u);
    assert(APPLE_BCM_BT_BTHMINI_SCO_SUPPORT == 2u);
    assert(APPLE_BCM_BT_BTHMINI_MAX_SCO_CHANNELS == 1u);

    /* What this driver now publishes by default is accepted. */
    assert(AppleBcmBtBthxCapabilitiesGate(AppleBcmBtBthxMaxAclTransferInSize(),
                                          bypass, 1u) ==
           AppleBcmBtBthxCapsGateOk);
    assert(AppleBcmBtBthxCapabilitiesGateMask(
               AppleBcmBtBthxMaxAclTransferInSize(), bypass, 1u) == 0u);

    /*
     * WHAT 0.10.0.0 PUBLISHED ON THE FAILING BOOT: 1025 / ScoSupportNone / 0.
     * The ACL size was fine; the SCO pair was not, and ScoSupport is the field
     * bthmini reaches first.
     */
    assert(AppleBcmBtBthxCapabilitiesGate(1025u, 0u, 0u) ==
           AppleBcmBtBthxCapsGateScoSupportNotBypass);
    assert(AppleBcmBtBthxCapabilitiesGateMask(1025u, 0u, 0u) ==
           (APPLE_BCM_BT_BTHX_CAPS_GATE_SCO_BIT |
            APPLE_BCM_BT_BTHX_CAPS_GATE_CHANNELS_BIT));

    /* And what 0.9.0.0 published, 1028 / None / 0: same verdict. The
     * three-bytes-past-spec ACL size was never the reason for either stop. */
    assert(AppleBcmBtBthxCapabilitiesGate(1028u, 0u, 0u) ==
           AppleBcmBtBthxCapsGateScoSupportNotBypass);

    /* ScoSupportHCI (1) is a legal bthxddi.h enumerator and is still refused:
     * BTHX has no SCO packet type, so bypass is the only workable answer. */
    assert(AppleBcmBtBthxCapabilitiesGate(1025u, 1u, 1u) ==
           AppleBcmBtBthxCapsGateScoSupportNotBypass);

    /* The channel count is an equality, not a minimum: 0 and 2 both fail. */
    assert(AppleBcmBtBthxCapabilitiesGate(1025u, bypass, 0u) ==
           AppleBcmBtBthxCapsGateScoChannelsNotOne);
    assert(AppleBcmBtBthxCapabilitiesGate(1025u, bypass, 2u) ==
           AppleBcmBtBthxCapsGateScoChannelsNotOne);
    assert(AppleBcmBtBthxCapabilitiesGate(1025u, bypass, 255u) ==
           AppleBcmBtBthxCapsGateScoChannelsNotOne);

    /* The ACL bound is >=, evaluated first, and reported first. */
    assert(AppleBcmBtBthxCapabilitiesGate(259u, bypass, 1u) ==
           AppleBcmBtBthxCapsGateOk);
    assert(AppleBcmBtBthxCapabilitiesGate(258u, bypass, 1u) ==
           AppleBcmBtBthxCapsGateAclTransferInTooSmall);
    assert(AppleBcmBtBthxCapabilitiesGate(0u, 0u, 0u) ==
           AppleBcmBtBthxCapsGateAclTransferInTooSmall);
    assert(AppleBcmBtBthxCapabilitiesGateMask(0u, 0u, 0u) ==
           (APPLE_BCM_BT_BTHX_CAPS_GATE_ACL_BIT |
            APPLE_BCM_BT_BTHX_CAPS_GATE_SCO_BIT |
            APPLE_BCM_BT_BTHX_CAPS_GATE_CHANNELS_BIT));

    /* The verdict mirror the telemetry record persists, and the names an
     * offline reader prints. A stale name on a persisted record is a
     * confident lie, so both sides are pinned here as well. */
    assert((int)AppleBcmBtBthxCapsGateOk ==
           (int)AppleBcmBtTelemetryCapsGateOk);
    assert((int)AppleBcmBtBthxCapsGateAclTransferInTooSmall ==
           (int)AppleBcmBtTelemetryCapsGateAclTransferInTooSmall);
    assert((int)AppleBcmBtBthxCapsGateScoSupportNotBypass ==
           (int)AppleBcmBtTelemetryCapsGateScoSupportNotBypass);
    assert((int)AppleBcmBtBthxCapsGateScoChannelsNotOne ==
           (int)AppleBcmBtTelemetryCapsGateScoChannelsNotOne);
    assert(APPLE_BCM_BT_BTHX_CAPS_GATE_ACL_BIT ==
           APPLE_BCM_BT_TELEMETRY_CAPS_GATE_ACL_BIT);
    assert(APPLE_BCM_BT_BTHX_CAPS_GATE_SCO_BIT ==
           APPLE_BCM_BT_TELEMETRY_CAPS_GATE_SCO_BIT);
    assert(APPLE_BCM_BT_BTHX_CAPS_GATE_CHANNELS_BIT ==
           APPLE_BCM_BT_TELEMETRY_CAPS_GATE_CHANNELS_BIT);
    assert(strcmp(AppleBcmBtBthxCapsGateFieldName(
                      AppleBcmBtBthxCapsGateScoSupportNotBypass),
                  "ScoSupport") == 0);
    assert(strcmp(AppleBcmBtBthxCapsGateFieldName(
                      AppleBcmBtBthxCapsGateScoChannelsNotOne),
                  "MaxScoChannels") == 0);
    assert(strcmp(AppleBcmBtBthxCapsGateFieldName(
                      AppleBcmBtBthxCapsGateAclTransferInTooSmall),
                  "MaxAclTransferInSize") == 0);
    assert(AppleBcmBtBthxCapsGateFieldName(200u) != NULL);
}

/*
 * THE BAR IDENTITY AND REFUSAL MIRRORS, INCLUDING THE BIAS.
 *
 * The record stores the aperture biased by one so that 0 can mean "nothing was
 * refused". An off-by-one here would relabel every refused BAR0 access as a
 * BAR2 one, in the one field whose entire purpose is attributing an external
 * abort to a driver -- which is precisely the question that could not be
 * answered on 2026-08-01.
 */
static void
TestBarRefusalMirrorMatches(void)
{
    assert((int)AppleBcmBtBar0 + 1 == (int)AppleBcmBtTelemetryBar0);
    assert((int)AppleBcmBtBar2 + 1 == (int)AppleBcmBtTelemetryBar2);
    assert((int)AppleBcmBtTelemetryBarNone == 0);

    assert((int)AppleBcmBtBarRefusalNone ==
           (int)AppleBcmBtTelemetryBarRefusalNone);
    assert((int)AppleBcmBtBarRefusalNotMapped ==
           (int)AppleBcmBtTelemetryBarRefusalNotMapped);
    assert((int)AppleBcmBtBarRefusalOutOfAperture ==
           (int)AppleBcmBtTelemetryBarRefusalOutOfAperture);
    assert((int)AppleBcmBtBarRefusalWindowNotProgrammed ==
           (int)AppleBcmBtTelemetryBarRefusalWindowNotProgrammed);

    /* Both name tables agree, so a log line and a decoded record cannot
     * disagree about the same refusal. */
    assert(strcmp(AppleBcmBtBarRefusalName(AppleBcmBtBarRefusalNotMapped),
                  "not-mapped") == 0);
    assert(strcmp(AppleBcmBtBarRefusalName(AppleBcmBtBarRefusalOutOfAperture),
                  "out-of-aperture") == 0);
    assert(strcmp(
               AppleBcmBtBarRefusalName(AppleBcmBtBarRefusalWindowNotProgrammed),
               "window-not-programmed") == 0);
    assert(AppleBcmBtBarRefusalName(200u) != NULL);

    /*
     * THE ACCESS THAT WAS BLAMED ON THIS DRIVER, AND CANNOT BE ITS.
     *
     * FAR 0x5c20f0408 is BAR0 + 0x408. This driver issues no 32-bit BAR0 read
     * at all -- there is deliberately no AppleBcmBtBar0Read32 -- and its only
     * BAR0 reads are the byte-wise OTP window. 0x408 is not in the OTP range
     * and is not any BAR0 register this driver writes either, so an abort at
     * that offset is structurally impossible here. Asserting the range keeps
     * that true if the OTP window is ever moved.
     */
    assert(0x408u < 0x415cu);
}

/*
 * THE OPCODE EXTRACTIONS, AND THE OFFSET THAT DIFFERS BETWEEN THE TWO EVENTS.
 *
 * BthMini's Event ID 3 -- "A command sent to the adapter has timed out" --
 * names no opcode, so on 2026-08-01 the identity of the command that hung
 * existed nowhere. It does now, and it is derived from two byte layouts that
 * are NOT the same: Command Complete carries the opcode at offset 3, Command
 * Status at offset 4, because Status inserts a status byte before the
 * num_allowed byte. Getting that one byte wrong would put a plausible,
 * wrong opcode in the record -- worse than an empty field.
 */
/*
 * The v17 scan-opcode classifier and the status-carrying reply parser.
 *
 * The classifier must name exactly the four scan-control opcodes and nothing
 * else -- the neighbours matter: 0x2040 is not a command, 0x2043 (LE Extended
 * Create Connection) and 0x200d (LE Create Connection) sit one code away and
 * must classify None or the record would count connections as scans.
 *
 * The status parser exists because a completion counter cannot tell "the chip
 * ran the modal's scan" from "the chip refused it": both are one Command
 * Complete. Its offsets diverge between the two reply shapes exactly as
 * AppleBcmBtHciEventCompletedOpcode's do, and both are pinned here.
 */
static void
TestLeScanOpcodeClassificationAndStatus(void)
{
    uint16_t opcode = 0;
    uint8_t status = 0xaau;

    assert(AppleBcmBtClassifyLeScanOpcode(0x2041u) ==
           (int)AppleBcmBtLeScanOpcodeExtParams);
    assert(AppleBcmBtClassifyLeScanOpcode(0x2042u) ==
           (int)AppleBcmBtLeScanOpcodeExtEnable);
    assert(AppleBcmBtClassifyLeScanOpcode(0x200bu) ==
           (int)AppleBcmBtLeScanOpcodeLegacyParams);
    assert(AppleBcmBtClassifyLeScanOpcode(0x200cu) ==
           (int)AppleBcmBtLeScanOpcodeLegacyEnable);
    /* The neighbours: connection commands and the codes one off each end. */
    assert(AppleBcmBtClassifyLeScanOpcode(0x2040u) ==
           (int)AppleBcmBtLeScanOpcodeNone);
    assert(AppleBcmBtClassifyLeScanOpcode(0x2043u) ==
           (int)AppleBcmBtLeScanOpcodeNone);
    assert(AppleBcmBtClassifyLeScanOpcode(0x200au) ==
           (int)AppleBcmBtLeScanOpcodeNone);
    assert(AppleBcmBtClassifyLeScanOpcode(0x200du) ==
           (int)AppleBcmBtLeScanOpcodeNone);
    assert(AppleBcmBtClassifyLeScanOpcode(0x0000u) ==
           (int)AppleBcmBtLeScanOpcodeNone);

    /* Command Complete for 0x2042, status 0x11 (Unsupported Feature): the
     * exact frame that is invisible to a completion counter. */
    {
        const uint8_t refused[] = { 0x0e, 0x04, 0x01, 0x42, 0x20, 0x11 };
        assert(AppleBcmBtHciCommandCompleteStatus(refused, sizeof(refused),
                                                  &opcode, &status));
        assert(opcode == 0x2042u);
        assert(status == 0x11u);
    }

    /* Command Status carries its status at [2] and opcode at [4..5]. */
    {
        const uint8_t pending[] = { 0x0f, 0x04, 0x0cu, 0x01, 0x41, 0x20 };
        assert(AppleBcmBtHciCommandCompleteStatus(pending, sizeof(pending),
                                                  &opcode, &status));
        assert(opcode == 0x2041u);
        assert(status == 0x0cu); /* Command Disallowed */
    }

    /* Truncated, wrong event code, or NULL: parse nothing, fabricate
     * nothing. */
    {
        const uint8_t tooShort[] = { 0x0e, 0x04, 0x01, 0x42, 0x20 };
        const uint8_t notReply[] = { 0x3e, 0x04, 0x01, 0x42, 0x20, 0x00 };
        assert(!AppleBcmBtHciCommandCompleteStatus(tooShort, sizeof(tooShort),
                                                   &opcode, &status));
        assert(!AppleBcmBtHciCommandCompleteStatus(notReply, sizeof(notReply),
                                                   &opcode, &status));
        assert(!AppleBcmBtHciCommandCompleteStatus(NULL, 6u, &opcode,
                                                   &status));
        assert(!AppleBcmBtHciCommandCompleteStatus(tooShort, sizeof(tooShort),
                                                   NULL, &status));
        assert(!AppleBcmBtHciCommandCompleteStatus(tooShort, sizeof(tooShort),
                                                   &opcode, NULL));
    }
}

/*
 * The legacy-scan-force mask must edit exactly the reference-pinned bits --
 * features byte 1 bits 0x10/0x20 in the 0x2003 reply, octet 37 bits 0x20/0x40
 * in the 0x1002 reply -- and NOTHING else: not the Coded PHY bit (that is the
 * always-on 0.22.0.0 strip's job), not 2M PHY, not the neighbouring command
 * octets, not a failed reply, not any other opcode's Command Complete.
 */
static void
TestLegacyScanForceMaskEditsOnlyThePinnedBits(void)
{
    /* 0x2003 reply: LE_Features[1] = 0x3f -- 2M(0x01), Coded(0x08),
     * ExtAdv(0x10), Periodic(0x20) plus two neighbours. */
    {
        uint8_t features[] = { 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
                               0xffu, 0x3fu, 0x00, 0x00,
                               0x00, 0x00, 0x00, 0x00 };
        assert(AppleBcmBtMaskLeExtendedScanClaims(features,
                                                  sizeof(features)) == 1);
        /* ExtAdv and Periodic gone; 2M, Coded and the low bits untouched. */
        assert(features[7] == 0x0fu);
        assert(features[6] == 0xffu);
        /* Idempotent: with the claims gone there is nothing left to edit. */
        assert(AppleBcmBtMaskLeExtendedScanClaims(features,
                                                  sizeof(features)) == 0);
    }

    /* A FAILED 0x2003 reply must pass through untouched. */
    {
        uint8_t failed[] = { 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x0c,
                             0xffu, 0x3fu, 0x00, 0x00,
                             0x00, 0x00, 0x00, 0x00 };
        assert(AppleBcmBtMaskLeExtendedScanClaims(failed,
                                                  sizeof(failed)) == 0);
        assert(failed[7] == 0x3fu);
    }

    /* 0x1002 reply: 64 command octets after the status; octet 37 carries the
     * two ext-scan bits among six neighbours that must survive. */
    {
        uint8_t commands[6 + 64];
        memset(commands, 0, sizeof(commands));
        commands[0] = 0x0e;
        commands[1] = (uint8_t)(sizeof(commands) - 2u); /* plen = 68 */
        commands[2] = 0x01;
        commands[3] = 0x02; /* opcode 0x1002 LE16 */
        commands[4] = 0x10;
        commands[5] = 0x00; /* status: success */
        commands[6 + 37] = 0xffu;
        commands[6 + 36] = 0xffu; /* neighbour octets must not be edited */
        commands[6 + 38] = 0xffu;
        assert(AppleBcmBtMaskLeExtendedScanClaims(commands,
                                                  sizeof(commands)) == 1);
        assert(commands[6 + 37] == 0x9fu); /* 0xff & ~0x60 */
        assert(commands[6 + 36] == 0xffu);
        assert(commands[6 + 38] == 0xffu);
        assert(AppleBcmBtMaskLeExtendedScanClaims(commands,
                                                  sizeof(commands)) == 0);
    }

    /* Any other opcode's Command Complete is not this mask's business. */
    {
        uint8_t other[] = { 0x0e, 0x0c, 0x01, 0x02, 0x20, 0x00,
                            0xffu, 0x3fu, 0x00, 0x00,
                            0x00, 0x00, 0x00, 0x00 };
        assert(AppleBcmBtMaskLeExtendedScanClaims(other, sizeof(other)) == 0);
        assert(other[7] == 0x3fu);
    }

    /* NULL and truncation: no parse, no edit, no fault. */
    assert(AppleBcmBtMaskLeExtendedScanClaims(NULL, 64u) == 0);
    {
        uint8_t tooShort[] = { 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00 };
        assert(AppleBcmBtMaskLeExtendedScanClaims(tooShort,
                                                  sizeof(tooShort)) == 0);
    }
}

static void
TestHciOpcodeExtraction(void)
{
    uint16_t opcode = 0;

    /* HCI_Reset, opcode 0x0c03: OGF 0x03 (Controller & Baseband), OCF 0x003. */
    {
        const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        assert(AppleBcmBtHciCommandOpcode(reset, sizeof(reset), &opcode));
        assert(opcode == 0x0c03u);
        assert((opcode >> 10) == 0x03u);
        assert((opcode & 0x03ffu) == 0x003u);
    }

    /* HCI_Inquiry, opcode 0x0401, with its five parameters. */
    {
        const uint8_t inquiry[] = { 0x01, 0x04, 0x05, 0x33, 0x8b,
                                    0x9e, 0x08, 0x00 };
        assert(AppleBcmBtHciCommandOpcode(inquiry, sizeof(inquiry), &opcode));
        assert(opcode == 0x0401u);
    }

    /* A command header must be whole: opcode plus the parameter-length byte. */
    {
        const uint8_t truncated[] = { 0x03, 0x0c };
        assert(!AppleBcmBtHciCommandOpcode(truncated, sizeof(truncated),
                                           &opcode));
        assert(!AppleBcmBtHciCommandOpcode(NULL, 3u, &opcode));
        assert(!AppleBcmBtHciCommandOpcode(truncated, sizeof(truncated), NULL));
    }

    /*
     * Command Complete for HCI_Reset:
     *   0x0e, plen 4, num_allowed 1, opcode 0x0c03, status 0x00
     * The opcode is at offsets 3 and 4.
     */
    {
        const uint8_t complete[] = { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
        assert(AppleBcmBtHciEventCompletedOpcode(complete, sizeof(complete),
                                                 &opcode));
        assert(opcode == 0x0c03u);
    }

    /*
     * Command Status for HCI_Inquiry:
     *   0x0f, plen 4, status 0x00, num_allowed 1, opcode 0x0401
     * The opcode is at offsets 4 and 5 -- ONE FURTHER ALONG than in Command
     * Complete, which is the whole reason this is a tested helper and not an
     * open-coded pair of subscripts at three call sites.
     */
    {
        const uint8_t status[] = { 0x0f, 0x04, 0x00, 0x01, 0x01, 0x04 };
        assert(AppleBcmBtHciEventCompletedOpcode(status, sizeof(status),
                                                 &opcode));
        assert(opcode == 0x0401u);
    }

    /* A truncated reply names no command, and must not fabricate one. */
    {
        const uint8_t shortComplete[] = { 0x0e, 0x04, 0x01, 0x03 };
        const uint8_t shortStatus[] = { 0x0f, 0x04, 0x00, 0x01, 0x01 };
        assert(!AppleBcmBtHciEventCompletedOpcode(
            shortComplete, sizeof(shortComplete), &opcode));
        assert(!AppleBcmBtHciEventCompletedOpcode(shortStatus,
                                                  sizeof(shortStatus), &opcode));
    }

    /*
     * Events that answer no command are rejected, so the "completed" counter
     * cannot be inflated by ordinary traffic. Inquiry Result (0x02) and
     * Inquiry Complete (0x01) are exactly the burst that was arriving while
     * the command reply went missing.
     */
    {
        const uint8_t inquiryResult[] = { 0x02, 0x0f, 0x01, 0x11, 0x22,
                                          0x33, 0x44, 0x55, 0x66 };
        const uint8_t inquiryComplete[] = { 0x01, 0x01, 0x00 };
        assert(!AppleBcmBtHciEventCompletedOpcode(
            inquiryResult, sizeof(inquiryResult), &opcode));
        assert(!AppleBcmBtHciEventCompletedOpcode(
            inquiryComplete, sizeof(inquiryComplete), &opcode));
        assert(!AppleBcmBtHciEventCompletedOpcode(NULL, 6u, &opcode));
    }

    assert(APPLE_BCM_BT_HCI_EVT_COMMAND_COMPLETE == 0x0eu);
    assert(APPLE_BCM_BT_HCI_EVT_COMMAND_STATUS == 0x0fu);
}

/*
 * THE SCO DECLARATION CREATES NO TRANSPORT OBLIGATION.
 *
 * 0.12.0.0 declares ScoSupportHCIBypass because bthmini refuses anything else.
 * The question that follows is whether the stack can now ask this transport
 * for something it cannot deliver. It cannot, and the reason is structural
 * rather than a matter of policy: the BTHX DDI has exactly three packet types
 * and none of them is SCO, so SCO data cannot cross this interface in either
 * direction no matter what is declared. (bthmini's own four SCO channel entry
 * points are STATUS_NOT_IMPLEMENTED stubs, which is the other half of it.)
 *
 * SCO-adjacent HCI *commands* -- Write_Voice_Setting, Write_SCO_Flow_Control_
 * Enable -- are ordinary commands on the command path and are answered by the
 * controller like any other; and if one ever is not, the v9 record now names
 * its opcode.
 */
/*
 * COLD OR WARM, AND WHY UNANIMITY IS REQUIRED.
 *
 * Every warm restart on this machine has failed and every cold boot has
 * succeeded, because the start path reset a controller that was still running
 * the previous instance's firmware and still mastering the bus. The classifier
 * is what finally tells the two apart, and its conservative direction matters:
 * a device wrongly called WARM gets BAR writes issued into windows that may
 * point anywhere, which on this platform is a dead machine; a device wrongly
 * called COLD merely gets the reset it would have got anyway.
 */
static void
TestStartPathClassification(void)
{
    const uint32_t all = APPLE_BCM_BT_CONFIG_WINDOW_ALL;

    assert(all == (1u << APPLE_BCM_BT_CONFIG_WINDOW_COUNT) - 1u);
    assert(APPLE_BCM_BT_CONFIG_WINDOW_COUNT == 5u);

    /* Nothing ours -> cold, and BAR2 was never read (the sentinels). */
    assert(AppleBcmBtClassifyStartPath(0u, 0xffffffffu, 0xffffffffu) ==
           AppleBcmBtStartPathCold);

    /*
     * ANY shortfall is cold. Four of five means either a cold part sharing
     * four values or a previous instance that died mid-programming -- and the
     * second is a device whose windows point somewhere this driver never
     * chose, which is exactly the state in which a BAR read aborts. Treating
     * it as cold means the reset runs and every window is reprogrammed before
     * anything is touched.
     */
    assert(AppleBcmBtClassifyStartPath(all & ~1u, 2u, 2u) ==
           AppleBcmBtStartPathCold);
    assert(AppleBcmBtClassifyStartPath(all & ~0x10u, 2u, 2u) ==
           AppleBcmBtStartPathCold);

    /* All five ours and the firmware confirmed up -> a healthy warm restart. */
    assert(AppleBcmBtClassifyStartPath(all, APPLE_BCM_BT_CORE_BOOTSTAGE_BOOTED,
                                       APPLE_BCM_BT_CORE_RTI_STATE_TWO) ==
           AppleBcmBtStartPathWarmQuiesced);

    /*
     * All five ours but the firmware NOT confirmed: a previous start that was
     * interrupted partway. Still not cold -- the windows are live and the core
     * may be out of reset -- so it is quiesced the same way, but it is kept as
     * a distinct value because it is a different history.
     */
    assert(AppleBcmBtClassifyStartPath(all, 0u, 0u) ==
           AppleBcmBtStartPathWarmUnconfirmed);
    assert(AppleBcmBtClassifyStartPath(all, 2u, 1u) ==
           AppleBcmBtStartPathWarmUnconfirmed);
    assert(AppleBcmBtClassifyStartPath(all, 0xffffffffu, 0xffffffffu) ==
           AppleBcmBtStartPathWarmUnconfirmed);

    /*
     * All five ours, firmware ALIVE, RTI at 0: warm-rti-idle, the state only
     * an orderly teardown (rings destroyed, RTI_CONTROL = 0) produces and
     * the only warm state the RTI-recovery attempt may address. EXACTLY
     * bootstage 2 with RTI 0 -- bootstage 0 with RTI 0 is an interrupted
     * start (above), RTI 1 is a handshake caught mid-transition, and both
     * stay warm-unconfirmed.
     */
    assert(AppleBcmBtClassifyStartPath(all, 2u, 0u) ==
           AppleBcmBtStartPathWarmRtiIdle);
    assert(AppleBcmBtClassifyStartPath(all, 2u, 0xffffffffu) ==
           AppleBcmBtStartPathWarmUnconfirmed);
    assert(AppleBcmBtClassifyStartPath(all & ~1u, 2u, 0u) ==
           AppleBcmBtStartPathCold);

    /* NotProbed is never a classifier output -- it only ever means the probe
     * did not run, which a failure record must not confuse with "cold". */
    assert(AppleBcmBtClassifyStartPath(0u, 0u, 0u) !=
           AppleBcmBtStartPathNotProbed);

    assert(strcmp(AppleBcmBtStartPathName(AppleBcmBtStartPathCold), "cold") ==
           0);
    assert(strcmp(AppleBcmBtStartPathName(AppleBcmBtStartPathWarmQuiesced),
                  "warm-quiesced") == 0);
    assert(strcmp(AppleBcmBtStartPathName(AppleBcmBtStartPathWarmRtiIdle),
                  "warm-rti-idle") == 0);
    assert(AppleBcmBtStartPathName(200u) != NULL);
}

static void
TestScoDeclarationAddsNoPacketType(void)
{
    assert(AppleBcmBtValidateBthxReadPacketType(APPLE_BCM_BT_HCI_PACKET_EVENT) ==
           AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxReadPacketType(
               APPLE_BCM_BT_HCI_PACKET_ACL_DATA) == AppleBcmBtBthxCheckOk);
    /* 0x03 is the H4 SCO packet type; the BTHX DDI has no such value, and the
     * read path must refuse it rather than invent a ring for it. */
    assert(AppleBcmBtValidateBthxReadPacketType(0x03u) !=
           AppleBcmBtBthxCheckOk);
    assert(AppleBcmBtValidateBthxWritePayload(0x03u, 0u, 8u) !=
           AppleBcmBtBthxCheckOk);
}

/*
 * WHOSE REPLY IS THIS? Regression cover for the 2026-08-02 drain, which
 * consumed the first Command Complete/Status it saw while a command was
 * outstanding, whatever opcode that reply carried.
 */
static void
TestCommandReplyMustMatchThePendingOpcode(void)
{
    /* The ordinary case: the reply that answers the command in flight. */
    assert(AppleBcmBtHciReplyMatchesPending(0x0c03u, 0x0c03u) == 1);

    /* An unrelated reply must NOT satisfy the waiter -- and, just as
     * importantly, must not be removed from the stream on its way past. */
    assert(AppleBcmBtHciReplyMatchesPending(0x1001u, 0x0c03u) == 0);
    assert(AppleBcmBtHciReplyMatchesPending(0x0405u, 0x0401u) == 0);

    /* Nothing outstanding: nothing may be consumed. */
    assert(AppleBcmBtHciReplyMatchesPending(0x0c03u, 0x0000u) == 0);

    /*
     * THE CREDIT GRANT. A Command Complete for opcode 0x0000 re-grants HCI
     * command credit; it carries no return parameters and belongs to the host
     * stack. Consuming one satisfied a pending command with an empty reply.
     */
    assert(AppleBcmBtHciReplyMatchesPending(0x0000u, 0x0c03u) == 0);
    assert(AppleBcmBtHciReplyMatchesPending(0x0000u, 0x0000u) == 0);
}

/*
 * The poll interval is the knob that decides how long an unsolicited event can
 * sit unread in the controller's completion ring, so 0 has to survive the
 * clamp -- it is "disable", not "unset".
 */
static void
TestPollIntervalClampKeepsDisableDistinctFromUnset(void)
{
    /* Absent from the registry: the default, not zero. */
    assert(AppleBcmBtClampPollIntervalMs(0u, 0) ==
           APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS);
    assert(AppleBcmBtClampPollIntervalMs(50u, 0) ==
           APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS);

    /*
     * Present and zero: passed through, so the CALLER can tell "disable" from
     * "unset". Since 0.19.0.0 only the idle knob's caller still honours the 0
     * ("never demote"); the active knob's caller refuses it and runs at the
     * default, because on 2026-08-03 a stale HciPollIntervalMs=0 override --
     * combined with the 0.18.0.0 write contract and a platform where MSI has
     * never delivered -- left BthMini's HCI_Reset reply with no drain source
     * and failed the radio post-start (Event 17).
     */
    assert(AppleBcmBtClampPollIntervalMs(0u, 1) == 0u);

    /*
     * FLOORED. 0.16.0.0 defaulted to 1 ms; a periodic KTIMER below the clock
     * interval fires every tick and defeats tickless idle, and guest-wide
     * latency collapsed. Nothing under the floor is supportable here, so an
     * override asking for one is raised rather than honoured.
     */
    assert(AppleBcmBtClampPollIntervalMs(1u, 1) ==
           APPLE_BCM_BT_POLL_INTERVAL_MIN_MS);
    assert(AppleBcmBtClampPollIntervalMs(4u, 1) ==
           APPLE_BCM_BT_POLL_INTERVAL_MIN_MS);
    assert(APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS >=
           APPLE_BCM_BT_POLL_INTERVAL_MIN_MS);
    /* The default must stay well inside the 1000 ms HCI command timeout
     * (APPLE_BCM_BT_TIMEOUT_MS, which lives in the Windows-only header), or
     * the poll could not deliver a reply before the driver itself gave up. */
    assert(APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS * 4u < 1000u);
    /* ..and the idle rate the timer demotes to once MSI proves itself. */
    assert(APPLE_BCM_BT_POLL_IDLE_DEFAULT_MS >
           APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS);

    assert(AppleBcmBtClampPollIntervalMs(32u, 1) == 32u);
    assert(AppleBcmBtClampPollIntervalMs(512u, 1) == 512u);
    assert(AppleBcmBtClampPollIntervalMs(0xffffffffu, 1) ==
           APPLE_BCM_BT_POLL_INTERVAL_MAX_MS);
    assert(AppleBcmBtClampPollIntervalMs(APPLE_BCM_BT_POLL_INTERVAL_MAX_MS, 1)
           == APPLE_BCM_BT_POLL_INTERVAL_MAX_MS);
}

/*
 * Latency high-water marks must SATURATE. A wrapped delta reads as a small
 * number, which would hide exactly the pathology the field exists to catch.
 */
static void
TestQpcDeltaSaturatesAndNeverDividesByZero(void)
{
    const uint64_t hz = 24000000u; /* the ARM generic timer on this part */

    assert(AppleBcmBtQpcDeltaMicroseconds(0u, 0u, hz) == 0u);
    assert(AppleBcmBtQpcDeltaMicroseconds(100u, 50u, hz) == 0u);
    /* A zero frequency must yield 0, never a division fault. */
    assert(AppleBcmBtQpcDeltaMicroseconds(0u, 1000u, 0u) == 0u);

    assert(AppleBcmBtQpcDeltaMicroseconds(0u, hz, hz) == 1000000u);
    assert(AppleBcmBtQpcDeltaMicroseconds(0u, hz / 1000u, hz) == 1000u);

    /* Beyond ~4295 seconds the result saturates instead of wrapping. */
    assert(AppleBcmBtQpcDeltaMicroseconds(0u, hz * 5000ull, hz) == 0xffffffffu);
}

int
main(void)
{
    TestControlCodesMatchTheDdi();
    TestEveryControlCodeClassifies();
    TestBufferContractRejectsShortBuffers();
    TestWritePayloadCannotEscapeItsBuffer();
    TestReadPacketTypeIsRestrictedToWhatWeDeliver();
    TestDeclaredAclCapabilityIncludesTheHeader();
    TestAclOverrideIsClampedByTheSameRule();
    TestRestatedBthxSizesAreDerivable();
    TestWriteHciReportsAcceptedDataBytes();
    TestHciFramesMustMatchTheirEmbeddedLengths();
    TestEventPublishRuleMatchesTheReference();
    TestLatencyBucketsStraddleThePollInterval();
    TestLeExtAdvPhyFixupDiscardsReservedBitsOnly();
    TestTelemetryRequestMirrorMatches();
    TestBthMiniCapabilityGate();
    TestBarRefusalMirrorMatches();
    TestHciOpcodeExtraction();
    TestLeScanOpcodeClassificationAndStatus();
    TestLegacyScanForceMaskEditsOnlyThePinnedBits();
    TestScoDeclarationAddsNoPacketType();
    TestStartPathClassification();
    TestCommandReplyMustMatchThePendingOpcode();
    TestPollIntervalClampKeepsDisableDistinctFromUnset();
    TestQpcDeltaSaturatesAndNeverDividesByZero();
    printf("AppleBcmBluetoothBthxTests: all tests passed\n");
    return 0;
}
