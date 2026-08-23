/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Covers the pure logic added for real physical firmware bring-up:
 *
 *   - BAR aperture coverage validation, including the specific documentation
 *     error that would have rejected the real device.
 *   - ChipCommon chipid -> stepping-letter decode, against the value actually
 *     measured on a live J414s.
 *   - OTP-versus-silicon stepping agreement, the check that turns a silent
 *     firmware-selection dead end into a loud one.
 *   - The Bluetooth DART arena layout arithmetic, re-derived here rather than
 *     trusted from the header's own _Static_assert.
 *
 * Deliberately NOT covered here: the reconciled DART client ABI's own request
 * and reply validators live in drivers/AppleBcmCommon/AppleDartClientAbi.c and
 * belong to that module's suite; duplicating them would create two places to
 * update.
 */
#include "../AppleBcmBluetoothCore.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * Local copies of the geometry the driver header defines, so this test proves
 * the arithmetic independently instead of including the KMDF-only header (which
 * pulls in ntddk.h and cannot build on the host).
 *
 * Keeping them here also means a change to either side shows up as a test
 * failure rather than as two headers quietly agreeing on a new wrong value.
 */
#define TEST_BAR2_OFFSET_4388   0x200000u /* hci_bcm4377.c:2515 */
#define TEST_BAR2_RTI_WIN_SIZE  0x20049cu /* hci_bcm4377.c:90   */
#define TEST_OTP_OFFSET_4388    0x415cu   /* hci_bcm4377.c:2514 */
#define TEST_OTP_SIZE           0xe0u     /* hci_bcm4377.c:92   */

/*
 * Measured on a live J414s by write-all-ones/read-back-mask.
 *
 * UNRESOLVED DISAGREEMENT, recorded rather than picked: Mu's PciBusDxe resource
 * map for the same function reports `PCI [01|00|01:10] BT BAR0 bus 0xC2010000
 * len 0x8000` -- 32 KiB, half of this. Nothing in this driver depends on the
 * answer (the highest BAR0 byte it touches is 0x423c, which fits in either),
 * and the per-access planner asks about the length the PCI bus driver actually
 * assigned rather than about any figure written down here, so both are
 * exercised and neither is treated as authoritative.
 * See AppleBcmBluetoothBarAccessTests.c.
 */
#define TEST_REAL_BAR0_SIZE     0x10000u   /* 64 KiB */
#define TEST_REAL_BAR2_SIZE     0x1000000u /* 16 MiB */
/* drivers/AppleBcmWifi/README.md:83's incorrect BAR0 claim, which is
 * really brcmfmac's BRCMF_PCIE_REG_MAP_SIZE. */
#define TEST_DOC_BAR0_SIZE      0x8000u    /* 32 KiB */

static void
TestBarCoverageAcceptsRealHardware(void)
{
    /* The real, measured geometry must be accepted. */
    assert(AppleBcmBtValidateBarCoverage(TEST_REAL_BAR0_SIZE,
                                        TEST_REAL_BAR2_SIZE,
                                        TEST_BAR2_OFFSET_4388));
}

static void
TestBarCoverageIsNotAnEqualityCheck(void)
{
    /*
     * The whole point of a coverage check: a BAR *larger* than any documented
     * figure is fine. An equality-matching classifier would reject this, which
     * is precisely the bug that would have stopped the real device.
     */
    assert(AppleBcmBtValidateBarCoverage(0x100000u /* 1 MiB BAR0 */,
                                        0x4000000u /* 64 MiB BAR2 */,
                                        TEST_BAR2_OFFSET_4388));
}

static void
TestDocumentedBar0WouldHaveSufficedForBluetooth(void)
{
    /*
     * An honest negative result worth pinning: the highest BAR0 byte the
     * *Bluetooth* function touches is the end of the OTP window,
     * 0x415c + 0xe0 == 0x423c, which fits inside even the incorrectly
     * documented 32 KiB. So unlike the Wi-Fi function -- whose classifier
     * hard-matched 0x8000 and would have rejected the real 64 KiB BAR --
     * Bluetooth was never going to fail on the BAR0 size itself.
     *
     * The coverage check is still the right shape (it asks about the offsets we
     * touch, not about a documented figure), and this test records that the
     * doc error was harmless *here* rather than implying it was caught.
     */
    assert(TEST_OTP_OFFSET_4388 + TEST_OTP_SIZE == 0x423cu);
    assert(TEST_OTP_OFFSET_4388 + TEST_OTP_SIZE < TEST_DOC_BAR0_SIZE);
    assert(AppleBcmBtValidateBarCoverage(TEST_DOC_BAR0_SIZE,
                                        TEST_REAL_BAR2_SIZE,
                                        TEST_BAR2_OFFSET_4388));
}

static void
TestBarCoverageRejectsTooSmall(void)
{
    /* A BAR0 that genuinely cannot reach the OTP window must be refused. */
    assert(!AppleBcmBtValidateBarCoverage(0x4000u /* 16 KiB */,
                                         TEST_REAL_BAR2_SIZE,
                                         TEST_BAR2_OFFSET_4388));
    /* One byte short of the last OTP byte. */
    assert(!AppleBcmBtValidateBarCoverage(0x423bu, TEST_REAL_BAR2_SIZE,
                                         TEST_BAR2_OFFSET_4388));
    assert(AppleBcmBtValidateBarCoverage(0x423cu, TEST_REAL_BAR2_SIZE,
                                        TEST_BAR2_OFFSET_4388));

    /* A BAR2 that covers only the variant-relative offset but not the extra
     * 0x200000 BCM4388 adds on top is the classic two-part-addressing mistake;
     * it must be caught. */
    assert(!AppleBcmBtValidateBarCoverage(TEST_REAL_BAR0_SIZE,
                                         0x201000u,
                                         TEST_BAR2_OFFSET_4388));

    /* Exactly one byte short of the highest BAR2 byte touched. */
    assert(!AppleBcmBtValidateBarCoverage(
        TEST_REAL_BAR0_SIZE,
        TEST_BAR2_OFFSET_4388 + TEST_BAR2_RTI_WIN_SIZE + 3u,
        TEST_BAR2_OFFSET_4388));
    /* Exactly enough. */
    assert(AppleBcmBtValidateBarCoverage(
        TEST_REAL_BAR0_SIZE,
        TEST_BAR2_OFFSET_4388 + TEST_BAR2_RTI_WIN_SIZE + 4u,
        TEST_BAR2_OFFSET_4388));
}

static void
TestBar2AddressingIsTwoPart(void)
{
    /*
     * Pins the surprising fact that BCM4388 BOOTSTAGE lands at BAR2 + 0x400454,
     * not 0x200454: the BCM4377_BAR2_* constants already embed 0x200000
     * (hci_bcm4377.c:78) and BCM4388's variant adds a further 0x200000
     * (hci_bcm4377.c:2515). Getting this wrong reads a completely unrelated
     * register, which is exactly the class of error this project has been
     * bitten by before.
     */
    const uint32_t bootstageConstant = 0x200454u; /* hci_bcm4377.c:78 */

    assert(TEST_BAR2_OFFSET_4388 + bootstageConstant == 0x400454u);
    /* And it must sit inside the real 16 MiB BAR2. */
    assert(TEST_BAR2_OFFSET_4388 + bootstageConstant < TEST_REAL_BAR2_SIZE);
}

static void
TestSteppingFromChipId(void)
{
    char letter = 0;

    /* Measured on a live J414s: chip 0x4388, revision 4 => C0. */
    assert(AppleBcmBtSteppingFromChipId(0x10044388u, &letter));
    assert(letter == 'C');

    /* Revision boundary: brcmfmac CID_REV_MASK is bits[19:16], and this
     * project's threshold is rev<=3 => B, rev>=4 => C. */
    assert(AppleBcmBtSteppingFromChipId(0x10034388u, &letter) && letter == 'B');
    assert(AppleBcmBtSteppingFromChipId(0x10004388u, &letter) && letter == 'B');
    assert(AppleBcmBtSteppingFromChipId(0x100f4388u, &letter) && letter == 'C');

    /* A different chip must not be decoded as a 4388 stepping. */
    assert(!AppleBcmBtSteppingFromChipId(0x10044387u, &letter));
    assert(!AppleBcmBtSteppingFromChipId(0x00000000u, &letter));
    assert(!AppleBcmBtSteppingFromChipId(0x10044388u, NULL));
}

static void
TestSteppingAgreement(void)
{
    /* The expected, good case: OTP says c0, silicon says C. */
    assert(AppleBcmBtSteppingAgreesWithSilicon("c0", 'C'));
    assert(AppleBcmBtSteppingAgreesWithSilicon("C0", 'C'));
    assert(AppleBcmBtSteppingAgreesWithSilicon("c", 'C'));

    /*
     * The case that must be caught loudly: OTP claims B0 on C0 silicon. B0 has
     * no Tokara .ptb in this machine's macOS store
     * (drivers/AppleBcmWifi/README.md section 2.4), so trusting OTP here leads
     * to an unsatisfiable firmware resolution.
     */
    assert(!AppleBcmBtSteppingAgreesWithSilicon("b0", 'C'));
    assert(!AppleBcmBtSteppingAgreesWithSilicon("B0", 'C'));

    /* Fails closed on absent/empty input rather than assuming agreement. */
    assert(!AppleBcmBtSteppingAgreesWithSilicon(NULL, 'C'));
    assert(!AppleBcmBtSteppingAgreesWithSilicon("", 'C'));
}

static void
TestArenaLayoutFitsBluetoothPartition(void)
{
    /*
     * Re-derive the DART partition geometry from first principles instead of
     * trusting AppleBcmBluetoothDart.h's own assertion.
     *
     * The shared client window is 32 MiB at IOVA 0x20000000, split Wi-Fi
     * 24 MiB + Bluetooth 8 MiB, with one 16-KiB guard page at each end of each
     * partition (AppleDartWirelessCore.c partitions[]). So Bluetooth's usable
     * span is 8 MiB minus two guard pages.
     */
    const uint64_t granule = 0x4000u;               /* 16 KiB, page_shift 14 */
    const uint64_t btPartition = 0x800000u;         /* 8 MiB */
    const uint64_t btUsable = btPartition - 2u * granule;

    /* Arena components, matching AppleBcmBluetoothDart.h's documented layout. */
    const uint64_t firmwareMax = 4u * 1024u * 1024u;   /* FIRMWARE_MAX_SIZE */
    const uint64_t ipcRegion = 0x40000u;               /* DMA_SIZE */
    const uint64_t aclPool = APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE;
    const uint64_t aclPoolAligned = (aclPool + granule - 1u) & ~(granule - 1u);
    const uint64_t worstCase = firmwareMax + ipcRegion + 2u * aclPoolAligned;

    assert(btUsable == 0x7f8000u);
    /* 510 usable pages of 512. */
    assert(btUsable / granule == 510u);
    /* The worst-case arena must fit, with the documented value. */
    assert(worstCase == 0x488000u);
    assert(worstCase <= btUsable);

    /* Each ACL pool must hold one mapped payload per ring entry. */
    assert(aclPool ==
           (uint64_t)APPLE_BCM_BT_ACL_ENTRIES *
               APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);
    assert(aclPoolAligned == 0x24000u);
}

static void
TestSharedSidIsNotIsolation(void)
{
    /*
     * Both radios share DART stream 1 because iommu-map-mask 0xff00 drops the
     * device and function bits (t602x-die0.dtsi:1060-1064). Pin the two RIDs so
     * nobody "helpfully" gives Bluetooth its own SID, which the hardware cannot
     * do.
     */
    const uint32_t wifiRid = 0x100u;
    const uint32_t bluetoothRid = 0x101u;

    assert((wifiRid & 0xff00u) == (bluetoothRid & 0xff00u));
    /* ...and they are genuinely distinct functions of one device. */
    assert(wifiRid != bluetoothRid);
}


/* ------------------------------------------------------------------ *
 * Configuration save/restore around the driver's own function-level reset.
 *
 * These cover the regression that took an unhandled synchronous external
 * abort on a live J414s: the driver issued an FLR, which returns PCI
 * configuration space to its defaults, and then read BAR0 + 0x415c through a
 * function whose COMMAND register the reset had just cleared to 0x0000.
 *
 * The measured evidence the numbers below are pinned to:
 *   Wi-Fi (fn0) and the SD reader, both started normally: COMMAND == 1030
 *     decimal == 0x0406 == MEMORY_SPACE | BUS_MASTER | INTX_DISABLE.
 *   Both root ports: 1031 decimal == 0x0407, the same plus IO_SPACE, which is
 *     what a bridge looks like -- an independent check that these really are
 *     decimal COMMAND values and not something else.
 *   Bluetooth (fn1) at the moment of the abort: COMMAND == 0, MSI disabled,
 *     MSI address 0x0 -- i.e. exactly PCIe's post-FLR defaults.
 * ------------------------------------------------------------------ */

#define TEST_CMD_MEASURED_HEALTHY   0x0406u  /* 1030 decimal, fn0 and SD */
#define TEST_CMD_MEASURED_BRIDGE    0x0407u  /* 1031 decimal, root ports */
#define TEST_CMD_POST_FLR           0x0000u  /* fn1 at the abort */

static void
TestMeasuredCommandValuesDecodeAsClaimed(void)
{
    /* The healthy value really is memory + bus master + INTx disable... */
    assert(TEST_CMD_MEASURED_HEALTHY ==
           (APPLE_BCM_BT_CMD_MEMORY_SPACE | APPLE_BCM_BT_CMD_BUS_MASTER |
            APPLE_BCM_BT_CMD_INTX_DISABLE));
    /* ...and the bridges differ from it by exactly the IO space bit. */
    assert(TEST_CMD_MEASURED_BRIDGE ==
           (TEST_CMD_MEASURED_HEALTHY | APPLE_BCM_BT_CMD_IO_SPACE));

    assert(AppleBcmBtCommandEnablesMemoryDecode(TEST_CMD_MEASURED_HEALTHY));
    assert(AppleBcmBtCommandEnablesMemoryDecode(TEST_CMD_MEASURED_BRIDGE));
    /* The state that aborted the machine must be recognised as fatal. */
    assert(!AppleBcmBtCommandEnablesMemoryDecode(TEST_CMD_POST_FLR));
}

static void
TestMemoryDecodeCheckReadsCommandNotStatus(void)
{
    /*
     * The driver's only config accessor is 32-bit, so the check receives
     * COMMAND in the low half and STATUS in the high half. A device with busy
     * STATUS bits set and a cleared COMMAND must still be reported as not
     * decoding -- reading the wrong half here would have masked the bug.
     */
    assert(!AppleBcmBtCommandEnablesMemoryDecode(0xffff0000u));
    assert(AppleBcmBtCommandEnablesMemoryDecode(0x02100000u | 0x0406u));
}

static void
TestCommandRepairRestoresEverythingTheFunctionNeeds(void)
{
    uint32_t repaired = AppleBcmBtCommandWithMemoryDecode(TEST_CMD_POST_FLR);

    /* Memory decode, because every register access needs it. */
    assert(repaired & APPLE_BCM_BT_CMD_MEMORY_SPACE);
    /* Bus master, because this function DMAs its rings through the DART. */
    assert(repaired & APPLE_BCM_BT_CMD_BUS_MASTER);
    /* INTx disabled, because bring-up refuses to run on a line interrupt. */
    assert(repaired & APPLE_BCM_BT_CMD_INTX_DISABLE);
    /* IO space is not used by this function and must not be turned on. */
    assert((repaired & APPLE_BCM_BT_CMD_IO_SPACE) == 0u);
    /* The repair lands exactly on the value measured on the healthy peers. */
    assert(repaired == TEST_CMD_MEASURED_HEALTHY);

    /*
     * STATUS is write-1-to-clear. A repair must never carry status bits into
     * the write, or it silently clears errors the platform may still need.
     */
    assert((AppleBcmBtCommandWithMemoryDecode(0xffff0000u) >> 16) == 0u);
}

static void
TestRestoreOrderCoversEveryDwordExactlyOnce(void)
{
    uint32_t order[APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS];
    int seen[APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS] = { 0 };
    size_t count;
    size_t i;

    count = AppleBcmBtBuildConfigRestoreOrder(order, sizeof(order) /
                                                     sizeof(order[0]));
    assert(count == APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS);

    for (i = 0; i < count; i++) {
        assert(order[i] % 4u == 0u);
        assert(order[i] < APPLE_BCM_BT_CONFIG_SNAPSHOT_BYTES);
        assert(seen[order[i] / 4u] == 0);
        seen[order[i] / 4u] = 1;
    }
    for (i = 0; i < APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS; i++)
        assert(seen[i] == 1);
}

static size_t
TestFindRestoreStep(const uint32_t *Order, size_t Count, uint32_t Offset)
{
    size_t i;

    for (i = 0; i < Count; i++)
        if (Order[i] == Offset)
            return i;
    assert(0);
    return 0;
}

static void
TestRestoreOrderPutsBarsBeforeCommand(void)
{
    uint32_t order[APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS];
    size_t count = AppleBcmBtBuildConfigRestoreOrder(
        order, sizeof(order) / sizeof(order[0]));
    size_t command = TestFindRestoreStep(order, count,
                                         APPLE_BCM_BT_CFG_COMMAND);
    size_t bar;

    /*
     * pci_restore_config_space() (pci.c:1804-1805): "Restore BARs before the
     * command register." Enabling the decode first would leave a window in
     * which the function claims addresses it has not been told about yet.
     */
    for (bar = 0x10u; bar <= 0x24u; bar += 4u)
        assert(TestFindRestoreStep(order, count, (uint32_t)bar) < command);
}

static void
TestRestoreOrderPutsCapabilitiesBeforeDecodesComeBack(void)
{
    uint32_t order[APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS];
    size_t count = AppleBcmBtBuildConfigRestoreOrder(
        order, sizeof(order) / sizeof(order[0]));
    size_t command = TestFindRestoreStep(order, count,
                                         APPLE_BCM_BT_CFG_COMMAND);
    uint32_t offset;

    /*
     * The MSI capability lives in 0x40..0xfc and the FLR blanks it, which is
     * the other half of the measured damage (fn1 came back with MSI disabled
     * and a zero message address). Restoring it before COMMAND.BUS_MASTER
     * returns means the function cannot emit a message with a half-restored
     * capability.
     */
    for (offset = APPLE_BCM_BT_CFG_FIRST_CAP_OFFSET;
         offset < APPLE_BCM_BT_CONFIG_SNAPSHOT_BYTES; offset += 4u)
        assert(TestFindRestoreStep(order, count, offset) < command);
}

static void
TestRestoreOrderEndsOnTheReadOnlyIdentityDword(void)
{
    uint32_t order[APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS];
    size_t count = AppleBcmBtBuildConfigRestoreOrder(
        order, sizeof(order) / sizeof(order[0]));

    assert(order[count - 1u] == APPLE_BCM_BT_CFG_VENDOR_DEVICE);
}

static void
TestRestoreOrderRefusesAShortBuffer(void)
{
    uint32_t order[APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS];

    assert(AppleBcmBtBuildConfigRestoreOrder(order, 0u) == 0u);
    assert(AppleBcmBtBuildConfigRestoreOrder(
               order, APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS - 1u) == 0u);
    assert(AppleBcmBtBuildConfigRestoreOrder(NULL, sizeof(order) /
                                                   sizeof(order[0])) == 0u);
}

static void
TestRestoreNeverReplaysInitiateFlr(void)
{
    /* A plausible capability offset for this part; the value is arbitrary,
     * the arithmetic is what matters. */
    const uint32_t pcieCap = 0x70u;
    const uint32_t devControl = pcieCap + APPLE_BCM_BT_PCIE_DEVICE_CONTROL;

    /* Initiate FLR is masked out of the Device Control dword... */
    assert(AppleBcmBtSanitizeConfigRestoreValue(devControl, 0xffffffffu,
                                                pcieCap) ==
           (0xffffffffu & ~(uint32_t)APPLE_BCM_BT_PCIE_INITIATE_FLR));
    /* ...and only out of that dword. The neighbouring ones, and the same bit
     * position in any other register, are untouched. */
    assert(AppleBcmBtSanitizeConfigRestoreValue(devControl - 4u, 0xffffffffu,
                                                pcieCap) == 0xffffffffu);
    assert(AppleBcmBtSanitizeConfigRestoreValue(devControl + 4u, 0xffffffffu,
                                                pcieCap) == 0xffffffffu);
    /* With no PCI Express capability found, nothing is filtered at all. */
    assert(AppleBcmBtSanitizeConfigRestoreValue(devControl, 0xffffffffu, 0u) ==
           0xffffffffu);
    /* A value that never had the bit set is returned bit-identical. */
    assert(AppleBcmBtSanitizeConfigRestoreValue(devControl, 0x0000102fu,
                                                pcieCap) == 0x0000102fu);
}

static void
TestAllOnesIsTreatedAsAbsentNotAsData(void)
{
    /*
     * A function mid-FLR has its config requests completed as Unsupported
     * Request, which the host bridge synthesises as all-ones. Treating that
     * as a real COMMAND read would see IO/MEM/BUS_MASTER all "set" and march
     * straight into the BAR access that aborts.
     */
    assert(AppleBcmBtConfigReadIsAllOnes(0xffffffffu));
    assert(!AppleBcmBtConfigReadIsAllOnes(0xfffffffeu));
    assert(!AppleBcmBtConfigReadIsAllOnes(0u));
    assert(!AppleBcmBtConfigReadIsAllOnes(0x0000ffffu));
    /* All-ones would otherwise pass the decode check -- that is the trap. */
    assert(AppleBcmBtCommandEnablesMemoryDecode(0xffffffffu));
}

/*
 * THE CREATE-RING MESSAGE MUST CARRY EVERY FLAG THE RING TABLE DECLARES.
 *
 * bcm4377_create_transfer_ring composes exactly two flags
 * (hci_bcm4377.c:1043-1046): VIRTUAL for hci_d2h and sco_d2h, SYNC for
 * sco_h2d and sco_d2h. This driver's ring table has carried a Sync column
 * since physical bring-up, but until 0.21.0.0 the message builder took only
 * the Virtual bit -- so the topology this driver described to itself and the
 * topology it put on the wire disagreed on the two SCO rings, and nothing in
 * the tree compared them. This test is that comparison.
 */
static void
TestCreateTransferCarriesVirtualAndSync(void)
{
    APPLE_BCM_BT_CREATE_TRANSFER message;
    size_t index;
    static const uint8_t syncRings[] = { AppleBcmBtScoH2D, AppleBcmBtScoD2H };
    static const uint8_t virtualRings[] = { AppleBcmBtHciD2H,
                                            AppleBcmBtScoD2H };

    assert(APPLE_BCM_BT_TRANSFER_VIRTUAL == (1u << 7));
    assert(APPLE_BCM_BT_TRANSFER_SYNC == (1u << 8));

    /* Neither flag. */
    AppleBcmBtBuildCreateTransfer(&message, 1, 0x1000, 128, 1, 1, 260, 0, 0);
    assert(message.Flags == 0);

    /* Each flag alone, and both together -- they must not collide. */
    AppleBcmBtBuildCreateTransfer(&message, 2, 0, 128, 2, 2, 0, 1, 0);
    assert(message.Flags == APPLE_BCM_BT_TRANSFER_VIRTUAL);
    AppleBcmBtBuildCreateTransfer(&message, 3, 0x2000, 128, 3, 6, 260, 0, 1);
    assert(message.Flags == APPLE_BCM_BT_TRANSFER_SYNC);
    AppleBcmBtBuildCreateTransfer(&message, 4, 0, 128, 4, 6, 0, 1, 1);
    assert(message.Flags ==
           (APPLE_BCM_BT_TRANSFER_VIRTUAL | APPLE_BCM_BT_TRANSFER_SYNC));

    /*
     * And the table itself must still name the same rings the reference does.
     * A future edit that clears Sync on a SCO ring should fail here rather
     * than silently changing what firmware is told.
     */
    for (index = 0; index < sizeof(syncRings) / sizeof(syncRings[0]); index++) {
        const APPLE_BCM_BT_TRANSFER_RING_CONFIG *config =
            AppleBcmBtGetTransferRingConfig(syncRings[index]);
        assert(config != NULL);
        assert(config->Sync == 1);
    }
    for (index = 0; index < sizeof(virtualRings) / sizeof(virtualRings[0]);
         index++) {
        const APPLE_BCM_BT_TRANSFER_RING_CONFIG *config =
            AppleBcmBtGetTransferRingConfig(virtualRings[index]);
        assert(config != NULL);
        assert(config->Virtual == 1);
    }
    /* ..and no OTHER ring carries either flag. */
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtHciH2D)->Sync == 0);
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtHciH2D)->Virtual == 0);
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtAclD2H)->Sync == 0);
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtAclD2H)->Virtual == 0);
    /* acl_d2h is the ONE d2h_buffers_only ring (hci_bcm4377.c:1777). */
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtAclD2H)->D2hBuffersOnly
           == 1);
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtHciD2H)->D2hBuffersOnly
           == 0);
    assert(AppleBcmBtGetTransferRingConfig(AppleBcmBtScoD2H)->D2hBuffersOnly
           == 0);
}

/*
 * THE DESTROY-RING MESSAGES, BYTE FOR BYTE.
 *
 * bcm4377_hci_close tears every ring down with these (hci_bcm4377.c:
 * 1377-1396); the wire shape is msg_type, one pad byte, ring_id LE16, then
 * zeros to the fixed 0x34-byte control message (:234-241, :286-293). The
 * teardown these serve runs against live firmware on an orderly stop, so a
 * stray nonzero byte here is a message the firmware has never been shown.
 */
static void
TestDestroyRingMessagesMatchTheReference(void)
{
    APPLE_BCM_BT_DESTROY_RING message;
    const uint8_t *bytes = (const uint8_t *)&message;
    size_t index;

    assert(sizeof(message) == APPLE_BCM_BT_CONTROL_MESSAGE_SIZE);
    assert(APPLE_BCM_BT_CONTROL_DESTROY_TRANSFER == 3u);
    assert(APPLE_BCM_BT_CONTROL_DESTROY_COMPLETION == 4u);

    memset(&message, 0xa5, sizeof(message));
    AppleBcmBtBuildDestroyTransfer(&message, 6);
    assert(message.MessageType == APPLE_BCM_BT_CONTROL_DESTROY_TRANSFER);
    assert(message.RingId == 6);
    assert(bytes[1] == 0);
    for (index = 4; index < sizeof(message); index++)
        assert(bytes[index] == 0);

    memset(&message, 0x5a, sizeof(message));
    AppleBcmBtBuildDestroyCompletion(&message, 4);
    assert(message.MessageType == APPLE_BCM_BT_CONTROL_DESTROY_COMPLETION);
    assert(message.RingId == 4);
    assert(bytes[1] == 0);
    for (index = 4; index < sizeof(message); index++)
        assert(bytes[index] == 0);

    /* ring_id sits at bytes 2-3, little-endian, same as the create shapes. */
    AppleBcmBtBuildDestroyTransfer(&message, 0x0201);
    assert(bytes[2] == 0x01 && bytes[3] == 0x02);
}

int
main(void)
{
    TestBarCoverageAcceptsRealHardware();
    TestBarCoverageIsNotAnEqualityCheck();
    TestDocumentedBar0WouldHaveSufficedForBluetooth();
    TestBarCoverageRejectsTooSmall();
    TestBar2AddressingIsTwoPart();
    TestSteppingFromChipId();
    TestSteppingAgreement();
    TestArenaLayoutFitsBluetoothPartition();
    TestSharedSidIsNotIsolation();
    TestMeasuredCommandValuesDecodeAsClaimed();
    TestMemoryDecodeCheckReadsCommandNotStatus();
    TestCommandRepairRestoresEverythingTheFunctionNeeds();
    TestRestoreOrderCoversEveryDwordExactlyOnce();
    TestRestoreOrderPutsBarsBeforeCommand();
    TestRestoreOrderPutsCapabilitiesBeforeDecodesComeBack();
    TestRestoreOrderEndsOnTheReadOnlyIdentityDword();
    TestRestoreOrderRefusesAShortBuffer();
    TestRestoreNeverReplaysInitiateFlr();
    TestAllOnesIsTreatedAsAbsentNotAsData();
    TestCreateTransferCarriesVirtualAndSync();
    TestDestroyRingMessagesMatchTheReference();
    printf("AppleBcmBluetoothPhysicalTests: all tests passed\n");
    return 0;
}
