/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Covers the additions made to AppleBcmBluetoothCore.c/.h for physical
 * bring-up (BAR classification, config windows, ring topology table,
 * calibration/PTB command builders). The pre-existing synthetic-path
 * behaviour (context builder, doorbell/message-id encode/decode, synthetic
 * BAR classification, transfer/completion struct builders) is already
 * covered by the shared tests/AppleBcmWirelessCoreTests.c at the repo root
 * and is intentionally not duplicated here.
 */
#include "../AppleBcmBluetoothCore.h"
#include "../AppleBcmBluetoothOtp.h"

#include <assert.h>
#include <string.h>

static void
TestClassifyPhysicalBars(void)
{
    size_t bar0, bar2;

    assert(AppleBcmBtClassifyPhysicalBars(2, &bar0, &bar2));
    assert(bar0 == 0 && bar2 == 1);

    assert(!AppleBcmBtClassifyPhysicalBars(1, &bar0, &bar2));
    assert(!AppleBcmBtClassifyPhysicalBars(3, &bar0, &bar2));
    assert(!AppleBcmBtClassifyPhysicalBars(2, NULL, &bar2));
    assert(!AppleBcmBtClassifyPhysicalBars(2, &bar0, NULL));
}

static void
TestConfigWindowsMatchHciBcm4377(void)
{
    APPLE_BCM_BT_CONFIG_WINDOWS windows;

    AppleBcmBt4388GetConfigWindows(&windows);
    /* hci_bcm4377.c bcm4377_hw_variants[BCM4388]. */
    assert(windows.Bar0Window1 == 0x18002000u);
    assert(windows.Bar0Window2 == 0x18109000u);
    assert(windows.Core2Window1 == 0x18011000u);
    assert(windows.Core2Window2 == 0x18106000u);
    assert(windows.Bar2Window == 0x19000000u);
}

static void
TestSubsystemControlSetsBit16NotBit19(void)
{
    /* BCM4388 (unlike BCM4387) must not clear bit 19; only bit 16 is
     * unconditionally set for every chip variant. */
    assert(AppleBcmBt4388ApplySubsystemControl(0) == (1u << 16));
    assert(AppleBcmBt4388ApplySubsystemControl(1u << 19) ==
          ((1u << 19) | (1u << 16)));
    assert(AppleBcmBt4388ApplySubsystemControl(0xffffffffu) == 0xffffffffu);
}

static void
TestTransferRingTableMatchesDocumentedTopology(void)
{
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *hciH2d =
        AppleBcmBtGetTransferRingConfig(AppleBcmBtHciH2D);
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *hciD2h =
        AppleBcmBtGetTransferRingConfig(AppleBcmBtHciD2H);
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *scoH2d =
        AppleBcmBtGetTransferRingConfig(AppleBcmBtScoH2D);
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *scoD2h =
        AppleBcmBtGetTransferRingConfig(AppleBcmBtScoD2H);
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *aclH2d =
        AppleBcmBtGetTransferRingConfig(AppleBcmBtAclH2D);
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *aclD2h =
        AppleBcmBtGetTransferRingConfig(AppleBcmBtAclD2H);

    assert(hciH2d != NULL && hciH2d->Doorbell == 1 &&
          hciH2d->CompletionRingId == 1 && !hciH2d->Virtual);
    assert(hciD2h != NULL && hciD2h->Doorbell == 2 &&
          hciD2h->CompletionRingId == 2 && hciD2h->Virtual);

    /* drivers/AppleBcmWifi/README.md: "doorbells: control 0, HCI
     * 1/2, ACL 3/4, SCO 6." */
    assert(scoH2d != NULL && scoH2d->Doorbell == 6 && scoH2d->Sync);
    assert(scoD2h != NULL && scoD2h->Doorbell == 6 && scoD2h->Sync &&
          scoD2h->Virtual);
    assert(aclH2d != NULL && aclH2d->Doorbell == 3 &&
          aclH2d->CompletionRingId == 1 &&
          aclH2d->MappedPayloadSize == APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);
    assert(aclD2h != NULL && aclD2h->Doorbell == 4 &&
          aclD2h->CompletionRingId == 2 && aclD2h->D2hBuffersOnly);

    assert(AppleBcmBtGetTransferRingConfig(0xff) == NULL);
}

static void
TestCompletionRingTableMatchesDocumentedTopology(void)
{
    const APPLE_BCM_BT_COMPLETION_RING_CONFIG *control =
        AppleBcmBtGetCompletionRingConfig(0);
    const APPLE_BCM_BT_COMPLETION_RING_CONFIG *hciAck =
        AppleBcmBtGetCompletionRingConfig(1);
    const APPLE_BCM_BT_COMPLETION_RING_CONFIG *hciEvent =
        AppleBcmBtGetCompletionRingConfig(2);
    const APPLE_BCM_BT_COMPLETION_RING_CONFIG *scoAck =
        AppleBcmBtGetCompletionRingConfig(3);
    const APPLE_BCM_BT_COMPLETION_RING_CONFIG *scoEvent =
        AppleBcmBtGetCompletionRingConfig(4);

    assert(control != NULL && control->EntryCount == APPLE_BCM_BT_CONTROL_ACK_ENTRIES);
    assert(hciAck != NULL && hciAck->FooterSize == 0);
    assert(hciEvent != NULL &&
          hciEvent->FooterSize == (uint16_t)APPLE_BCM_BT_HCI_FOOTER_SIZE);
    assert(scoAck != NULL && scoAck->FooterSize == 0);
    assert(scoEvent != NULL &&
          scoEvent->FooterSize == (uint16_t)APPLE_BCM_BT_SCO_FOOTER_SIZE);
    assert(AppleBcmBtGetCompletionRingConfig(0xff) == NULL);
}

static void
TestRingOffsetsDoNotOverlapAndFitDmaSize(void)
{
    /*
     * Every ring's [offset, offset + size) must fit inside
     * APPLE_BCM_BT_DMA_SIZE and must not overlap any other ring's range.
     * This is exactly the class of bug that would silently corrupt an
     * adjacent ring's state at runtime, so it is worth proving mechanically
     * rather than only by inspection.
     */
    struct region { uint32_t start; uint32_t end; const char *name; };
    struct region regions[16];
    size_t count = 0;
    size_t i, j;
    static const uint8_t transferIds[] = {
        AppleBcmBtControlH2D, AppleBcmBtHciH2D, AppleBcmBtScoH2D,
        AppleBcmBtAclH2D, AppleBcmBtAclD2H,
    };
    static const uint8_t completionIds[] = { 0, 1, 2, 3, 4 };

    regions[count].start = APPLE_BCM_BT_CONTEXT_OFFSET;
    regions[count].end = APPLE_BCM_BT_CONTEXT_OFFSET + 0x68;
    regions[count++].name = "context";
    regions[count].start = APPLE_BCM_BT_RING_STATE_OFFSET;
    regions[count].end = APPLE_BCM_BT_RING_STATE_OFFSET + 0x3c;
    regions[count++].name = "ring-state";
    regions[count].start = APPLE_BCM_BT_PERIPHERAL_OFFSET;
    regions[count].end = APPLE_BCM_BT_PERIPHERAL_OFFSET + 0x20;
    regions[count++].name = "peripheral";

    for (i = 0; i < sizeof(transferIds) / sizeof(transferIds[0]); i++) {
        const APPLE_BCM_BT_TRANSFER_RING_CONFIG *config =
            AppleBcmBtGetTransferRingConfig(transferIds[i]);
        uint32_t stride;

        assert(config != NULL);
        if (config->Virtual)
            continue; /* no backing buffer */
        stride = (uint32_t)sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) +
                 (config->MappedPayloadSize != 0 ? 0 : config->FooterSize);
        assert(count < sizeof(regions) / sizeof(regions[0]));
        regions[count].start = config->RingOffset;
        regions[count].end = config->RingOffset + stride * config->EntryCount;
        regions[count++].name = "transfer";
        assert(regions[count - 1].end <= APPLE_BCM_BT_DMA_SIZE);
    }

    for (i = 0; i < sizeof(completionIds) / sizeof(completionIds[0]); i++) {
        const APPLE_BCM_BT_COMPLETION_RING_CONFIG *config =
            AppleBcmBtGetCompletionRingConfig(completionIds[i]);
        uint32_t stride;

        assert(config != NULL);
        stride = (uint32_t)sizeof(APPLE_BCM_BT_COMPLETION_ENTRY) +
                 config->FooterSize;
        assert(count < sizeof(regions) / sizeof(regions[0]));
        regions[count].start = config->RingOffset;
        regions[count].end = config->RingOffset + stride * config->EntryCount;
        regions[count++].name = "completion";
        assert(regions[count - 1].end <= APPLE_BCM_BT_DMA_SIZE);
    }

    for (i = 0; i < count; i++) {
        for (j = i + 1; j < count; j++) {
            int disjoint = regions[i].end <= regions[j].start ||
                           regions[j].end <= regions[i].start;
            assert(disjoint);
        }
    }
}

static void
TestChunkCount(void)
{
    assert(AppleBcmBtChunkCount(0, 10) == 0);
    assert(AppleBcmBtChunkCount(1, 10) == 1);
    assert(AppleBcmBtChunkCount(10, 10) == 1);
    assert(AppleBcmBtChunkCount(11, 10) == 2);
    assert(AppleBcmBtChunkCount(100, 0) == 0);
}

static void
TestBuildCalibrationCommand(void)
{
    uint8_t command[APPLE_BCM_BT_MAX_HCI_COMMAND_SIZE];
    uint8_t chunk[APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE];
    size_t length;
    size_t i;

    for (i = 0; i < sizeof(chunk); i++)
        chunk[i] = (uint8_t)(i & 0xff);

    length = AppleBcmBtBuildCalibrationCommand(command, sizeof(command), chunk,
                                               sizeof(chunk), 3);
    assert(length == 3 + APPLE_BCM_BT_CALIBRATION_COMMAND_SIZE);
    /* opcode 0xfd97, little-endian */
    assert(command[0] == 0x97 && command[1] == 0xfd);
    assert(command[2] == 1 + 2 + APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE);
    assert(command[3] == APPLE_BCM_BT_CALIBRATION_LEADING_BYTE);
    assert(command[4] == 3 && command[5] == 0); /* blocks_left LE16 */
    assert(memcmp(&command[6], chunk, sizeof(chunk)) == 0);

    /* A short final chunk must be zero-padded to the full chunk size, not
     * left with stale/uninitialized bytes. */
    length = AppleBcmBtBuildCalibrationCommand(command, sizeof(command), chunk,
                                               4, 0);
    assert(length == 3 + APPLE_BCM_BT_CALIBRATION_COMMAND_SIZE);
    assert(memcmp(&command[6], chunk, 4) == 0);
    for (i = 6 + 4; i < 6 + APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE; i++)
        assert(command[i] == 0);

    /* Buffer too small and chunk too large both fail closed. */
    assert(AppleBcmBtBuildCalibrationCommand(command, 5, chunk, sizeof(chunk),
                                             0) == 0);
    assert(AppleBcmBtBuildCalibrationCommand(command, sizeof(command), chunk,
                                             sizeof(chunk) + 1, 0) == 0);
}

static void
TestBuildPtbCommand(void)
{
    uint8_t command[APPLE_BCM_BT_MAX_HCI_COMMAND_SIZE];
    uint8_t chunk[APPLE_BCM_BT_PTB_CHUNK_SIZE];
    size_t length;
    size_t i;

    for (i = 0; i < sizeof(chunk); i++)
        chunk[i] = (uint8_t)((i * 3) & 0xff);

    length = AppleBcmBtBuildPtbCommand(command, sizeof(command), chunk,
                                       sizeof(chunk), 7);
    assert(length == 3 + APPLE_BCM_BT_PTB_COMMAND_SIZE);
    /* opcode 0xfe0d, little-endian; no leading byte (unlike calibration) */
    assert(command[0] == 0x0d && command[1] == 0xfe);
    assert(command[2] == 2 + APPLE_BCM_BT_PTB_CHUNK_SIZE);
    assert(command[3] == 7 && command[4] == 0);
    assert(memcmp(&command[5], chunk, sizeof(chunk)) == 0);
}

static void
TestBcm4388DeviceIdMatchesHciBcm4377(void)
{
    /* hci_bcm4377.c: #define BCM4388_DEVICE_ID 0x5f72 */
    assert(APPLE_BCM4388_BT_DEVICE_ID == 0x5f72u);
    assert(APPLE_BCM4387_BT_DEVICE_ID == 0x5f71u);
}

/*
 * THE ONE CONTEXT FIELD THAT IS NOT CORRECT AT ZERO.
 *
 * The control transfer ring is the only ring whose geometry is never
 * negotiated by a control message -- it is the ring that CARRIES those
 * messages -- so this structure is firmware's sole source for its stride.
 * hci_bcm4377.c:1667-1669 sets footer_size = control payload / 4 == 13.
 * AppleBcmBtBuildContext used to leave it at the memset's 0, so firmware
 * computed a 0x10 stride while the host wrote entries at 0x44 and the first
 * ring-creation message was read from the wrong offset and never acked.
 */
static void
TestBuildContextSetsControlRingStride(void)
{
    APPLE_BCM_BT_CONTEXT context;
    APPLE_BCM_BT_CONTEXT_ADDRESSES addresses;

    memset(&addresses, 0, sizeof(addresses));
    memset(&context, 0xaa, sizeof(context));
    AppleBcmBtBuildContext(&context, &addresses, APPLE_BCM_BT_CONTROL_ENTRIES,
                           APPLE_BCM_BT_CONTROL_ACK_ENTRIES, 0);

    assert(context.ControlTransferFooterWords ==
           APPLE_BCM_BT_CONTROL_MESSAGE_SIZE / 4u);
    assert(context.ControlTransferFooterWords == 13);
    /* The stride firmware derives must equal the stride AppleBcmBtSendControl
     * writes at: sizeof(entry) + payload. */
    assert(sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) +
               context.ControlTransferFooterWords * 4u ==
           sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) +
               APPLE_BCM_BT_CONTROL_MESSAGE_SIZE);

    /* Every OTHER field this builder leaves alone is genuinely 0 upstream
     * (hci_bcm4377.c:1655-1666), so a regression that zeroes the footer again
     * has to be visible as a difference from these. */
    assert(context.ControlTransferHeaderWords == 0);
    assert(context.ControlCompletionHeaderWords == 0);
    assert(context.ControlCompletionFooterWords == 0);
    assert(context.ControlTransferDoorbell == 0);
    assert(context.ControlTransferMsi == 0);
    assert(context.ControlCompletionMsi == 0);
    assert(context.ControlCompletionDoorbell == 0xffffu);
}

/*
 * hci_bcm4377.c:65-67. bcm4377_enqueue pokes _AWAKE (2) before every
 * doorbell, on every ring (:944-949); 0 is _UNQUIESCE, the RESUME value, and
 * writing it on the enqueue path -- as this driver used to -- is not the same
 * request.
 */
static void
TestSleepControlValuesAreNotInterchangeable(void)
{
    assert(APPLE_BCM_BT_BAR0_SLEEP_CONTROL_UNQUIESCE == 0);
    assert(APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE == 2);
    assert(APPLE_BCM_BT_BAR0_SLEEP_CONTROL_QUIESCE == 3);
    assert(APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE !=
           APPLE_BCM_BT_BAR0_SLEEP_CONTROL_UNQUIESCE);
}

/*
 * bcm4377_is_valid_bdaddr (hci_bcm4377.c:1398-1412) keys the dummy address
 * off hw->id, which for this part is the CHIP id 0x4388 -- not the PCI device
 * id 0x5f72. The header used to say "the PCI device ID (e.g. 0x5f72)", which
 * would have made the check silently never fire.
 */
static void
TestPlaceholderBdAddrUsesTheChipIdNotThePciId(void)
{
    static const uint8_t dummy[6] = { 0x93, 0x76, 0x00, 0x12, 0x88, 0x43 };
    static const uint8_t real[6] = { 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6 };

    assert(APPLE_BCM_BT_CHIP_ID == 0x4388u);
    assert(AppleBcmBtIsPlaceholderBdAddr(dummy, APPLE_BCM_BT_CHIP_ID));
    /* Keyed on the PCI device id instead, the very same dummy slips through. */
    assert(!AppleBcmBtIsPlaceholderBdAddr(dummy, 0x5f72u));
    assert(!AppleBcmBtIsPlaceholderBdAddr(real, APPLE_BCM_BT_CHIP_ID));
}

int
main(void)
{
    TestBuildContextSetsControlRingStride();
    TestSleepControlValuesAreNotInterchangeable();
    TestPlaceholderBdAddrUsesTheChipIdNotThePciId();
    TestClassifyPhysicalBars();
    TestConfigWindowsMatchHciBcm4377();
    TestSubsystemControlSetsBit16NotBit19();
    TestTransferRingTableMatchesDocumentedTopology();
    TestCompletionRingTableMatchesDocumentedTopology();
    TestRingOffsetsDoNotOverlapAndFitDmaSize();
    TestChunkCount();
    TestBuildCalibrationCommand();
    TestBuildPtbCommand();
    TestBcm4388DeviceIdMatchesHciBcm4377();
    return 0;
}
