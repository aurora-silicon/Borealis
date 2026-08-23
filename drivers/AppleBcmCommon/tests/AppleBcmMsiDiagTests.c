/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleBcmMsiDiag.h"

/*
 * The two independent constants that MUST be the same number, pulled in from
 * the two subsystems that own them so this test fails at build time if either
 * side is ever changed alone:
 *
 *   NTASI_AIC2_T6020_MSI_ADDRESS  -- what the HAL extension publishes as
 *                                    INTERRUPT_LINE_INITIALIZATION_BLOCK
 *                                    .MsiAddress, and therefore what pci.sys
 *                                    writes into the endpoint's MSI capability.
 *   NTASI_DART_MSI_DOORBELL_IOVA  -- the IOVA whose PTE the DART runtime
 *                                    installs pointing at the AIC doorbell.
 *
 * An MSI is a posted write issued by the endpoint, so it is DART-translated.
 * If those two ever drift, every message faults in the DART and is dropped,
 * and the symptom is indistinguishable from dead firmware. That failure mode
 * is expensive enough to deserve a compile-time guard rather than a comment.
 */
#include "../../AppleAic/aic2_platform.h"
#include "../../AppleDart/AppleDartRuntimeCore.h"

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

_Static_assert(NTASI_AIC2_T6020_MSI_ADDRESS == NTASI_DART_MSI_DOORBELL_IOVA,
               "the HAL extension's published MSI address and the DART's "
               "mapped doorbell IOVA must be the same number, or every "
               "message-signaled interrupt faults in the DART");
_Static_assert(NTASI_AIC2_T6020_MSI_DATA == 0,
               "the AIC line derivation below assumes MsiData == 0, so that "
               "MessageData is exactly the bitmap index");
_Static_assert(NTASI_APPLE_BCM_MSI_AIC_LINE_BASE == NTASI_AIC2_T6020_MSI_FIRST,
               "the line base mirrored into AppleBcmMsiDiag.h must match the "
               "HAL extension's published GsiBase");
_Static_assert(NTASI_APPLE_BCM_MSI_AIC_LINE_COUNT == NTASI_AIC2_T6020_MSI_COUNT,
               "the mirrored MSI bank width must match the HAL extension's");
_Static_assert(NTASI_APPLE_BCM_MSI_DOORBELL_IOVA == NTASI_AIC2_T6020_MSI_ADDRESS,
               "the mirrored doorbell IOVA must match what the HAL publishes");
_Static_assert(NTASI_APPLE_BCM_MSI_DOORBELL_IOVA == NTASI_DART_MSI_DOORBELL_IOVA,
               "the mirrored doorbell IOVA must match what the DART maps");

/*
 * A configuration-space snapshot shaped like the measured BCM4388 Wi-Fi
 * function: 14e4:4434, capability list present, MSI capability at 0x58 with
 * control 0x008a (32 messages capable, 64-bit capable, no per-vector masking).
 */
static void
BuildBcm4388Config(uint32_t *config, int msiEnabled, uint64_t address,
                   uint16_t data)
{
    memset(config, 0, APPLE_BCM_MSI_DIAG_CONFIG_BYTES);

    config[0] = 0x443414e4u;                      /* device:vendor */
    config[1] = (0x0010u << 16) | 0x0406u;        /* status | command */
    config[3] = 0x00000000u;
    config[13] = 0x00000048u;                     /* capabilities pointer */

    /* Power management capability at 0x48, next -> 0x58. */
    config[0x48 / 4] = (0x0003u << 16) | (0x58u << 8) | 0x01u;

    /*
     * MSI capability at 0x58. Control 0x008a == MSI Enable 0, multiple
     * message capable 5 (32), 64-bit address capable, per-vector masking
     * absent. Enabling it also sets multiple-message-enable 0 (one message),
     * which is what MessageNumberLimit=1 in the INF asks for.
     */
    {
        uint16_t control = 0x008au;

        if (msiEnabled)
            control = (uint16_t)(control | 0x0001u);
        config[0x58 / 4] = ((uint32_t)control << 16) | (0x68u << 8) | 0x05u;
        config[0x5c / 4] = (uint32_t)(address & 0xffffffffu);
        config[0x60 / 4] = (uint32_t)(address >> 32);
        config[0x64 / 4] = data;
    }

    /* Vendor-specific capability at 0x68, terminating the list. */
    config[0x68 / 4] = (0x0000u << 16) | (0x00u << 8) | 0x09u;
}

static void
TestDisabledCapabilityIsTheGap(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    BuildBcm4388Config(config, 0, 0, 0);
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse of a well-formed snapshot must succeed");
    CHECK(report.vendor_id == 0x14e4u && report.device_id == 0x4434u,
          "identity decode");
    CHECK(report.capability_list_present, "status bit 4 decode");
    CHECK(report.msi.valid && report.msi.offset == 0x58u,
          "the MSI capability must be found at the measured offset 0x58");
    CHECK(report.msi.multiple_capable == 5u,
          "control 0x008a advertises 32 messages");
    CHECK(report.msi.address_64, "control 0x008a is 64-bit capable");
    CHECK(!report.msi.per_vector_masking,
          "control 0x008a has no per-vector masking, as measured");
    CHECK(!report.msi.enabled, "MSI Enable must decode as clear");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_NOT_ENABLED,
          "a present-but-disabled capability is the 'nothing ever requested "
          "a message interrupt' verdict");
    CHECK(!report.derived_aic_line_valid,
          "no AIC line can be derived when nothing was allocated");
}

static void
TestArmedAtDoorbellIova(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    BuildBcm4388Config(config, 1, NTASI_DART_MSI_DOORBELL_IOVA, 7);
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.msi.enabled, "MSI Enable decode");
    CHECK(report.msi.address == NTASI_DART_MSI_DOORBELL_IOVA,
          "64-bit address reassembly");
    CHECK(report.msi.data == 7u, "message data decode");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_ARMED, "armed verdict");
    CHECK(report.derived_aic_line_valid &&
              report.derived_aic_line == NTASI_AIC2_T6020_MSI_FIRST + 7u,
          "the derived AIC line is GsiBase + MessageData because MsiData is 0");
    CHECK(ntasi_aic2_t6020_msi_contains(report.derived_aic_line),
          "the derived line must fall inside the registered MSI bank");
}

static void
TestForeignAddressIsCalledOut(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    /* The physical doorbell rather than the IOVA: the exact mistake that would
     * make every message fault inside the DART. */
    BuildBcm4388Config(config, 1, UINT64_C(0x0000000694000000), 0);
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_ENABLED_FOREIGN_ADDRESS,
          "an armed capability pointing anywhere but the mapped doorbell IOVA "
          "must be reported as foreign, not as armed");
    CHECK(!report.derived_aic_line_valid,
          "no line may be derived from an address the DART will fault");
}

static void
TestUnknownExpectedAddressDoesNotJudge(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    /* Expected address 0 means "the DART provider never answered", and the
     * address must then be reported without being judged. */
    BuildBcm4388Config(config, 1, UINT64_C(0x0000000694000000), 3);
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS, 0,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_ARMED,
          "with no expectation supplied, an enabled nonzero address is armed");
    CHECK(report.msi.address == UINT64_C(0x0000000694000000),
          "the address is still reported verbatim");
}

static void
TestZeroAddressIsItsOwnVerdict(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    BuildBcm4388Config(config, 1, 0, 0);
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_ENABLED_NO_ADDRESS,
          "enabled against address zero is distinct from foreign");
}

static void
TestThirtyTwoBitLayoutShiftsDataAndMask(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    memset(config, 0, sizeof(config));
    config[0] = 0x5f7214e4u;
    config[1] = (0x0010u << 16) | 0x0406u;
    config[13] = 0x00000058u;
    /* Control 0x0101: enabled, 32-bit address, per-vector masking present. */
    config[0x58 / 4] = (0x0101u << 16) | (0x00u << 8) | 0x05u;
    config[0x5c / 4] = 0xfffff000u; /* address */
    config[0x60 / 4] = 0x00000005u; /* data at +8 in the 32-bit layout */
    config[0x64 / 4] = 0xdeadbeefu; /* mask bits */
    config[0x68 / 4] = 0x0000000fu; /* pending bits */

    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(!report.msi.address_64, "32-bit layout decode");
    CHECK(report.msi.per_vector_masking, "per-vector masking decode");
    CHECK(report.msi.address == UINT64_C(0xfffff000),
          "a 32-bit address must not pick up garbage in the high dword");
    CHECK(report.msi.data == 5u,
          "data lives at +8, not +12, when the address is 32-bit");
    CHECK(report.msi.mask_bits == 0xdeadbeefu, "mask bits follow the data");
    CHECK(report.msi.pending_bits == 0x0000000fu, "pending bits follow mask");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_ARMED, "armed");
}

static void
TestAllOnesIsUnreadable(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;
    size_t index;

    for (index = 0; index < APPLE_BCM_MSI_DIAG_CONFIG_DWORDS; index++)
        config[index] = 0xffffffffu;
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "an all-ones snapshot is a successful parse with a specific verdict");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE,
          "all-ones means the function did not answer");
}

static void
TestCapabilityLoopIsBounded(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    memset(config, 0, sizeof(config));
    config[0] = 0x443414e4u;
    config[1] = (0x0010u << 16) | 0x0406u;
    config[13] = 0x00000040u;
    /* A capability whose next pointer points at itself. */
    config[0x40 / 4] = (0x0000u << 16) | (0x40u << 8) | 0x10u;

    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "a self-referential capability list must terminate");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_NO_CAPABILITY,
          "no MSI capability was reachable");
}

static void
TestMsixIsReportedSeparately(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    memset(config, 0, sizeof(config));
    config[0] = 0x443414e4u;
    config[1] = (0x0010u << 16) | 0x0406u;
    config[13] = 0x00000070u;
    /* MSI-X, enabled, function masked, table size 16. */
    config[0x70 / 4] = (0xc00fu << 16) | (0x00u << 8) | 0x11u;

    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.msix.valid && report.msix.enabled &&
              report.msix.function_masked && report.msix.table_size == 16u,
          "MSI-X control decode");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_NO_CAPABILITY,
          "MSI-X does not substitute for the MSI capability this driver asks "
          "for; the verdict must stay about MSI");
}

static void
TestTruncatedSnapshotIsRefusedNotGuessed(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    BuildBcm4388Config(config, 1, NTASI_DART_MSI_DOORBELL_IOVA, 0);
    CHECK(apple_bcm_msi_diag_parse(config, 8, NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "a short snapshot is a successful parse");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE,
          "fewer than 16 dwords cannot be reasoned about");

    /* A snapshot that stops short of the capability must not fabricate one. */
    CHECK(apple_bcm_msi_diag_parse(config, 20, NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_NO_CAPABILITY,
          "an unreachable capability is 'not found', never assumed present");
}

static void
TestCapabilityNearTheTopOfTheWindowDoesNotWrap(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    /*
     * An MSI capability at 0xf0 with a 64-bit address and per-vector masking
     * needs bytes up to 0xf0+20 == 0x104, past the 256-byte window. Carried in
     * a uint8_t those offsets would wrap to 0x00/0x04 and the vendor ID would
     * be reported as a message address -- a plausible-looking, entirely wrong
     * verdict. It must be refused instead.
     */
    memset(config, 0, sizeof(config));
    config[0] = 0x443414e4u;
    config[1] = (0x0010u << 16) | 0x0406u;
    config[13] = 0x000000f0u;
    config[0xf0 / 4] = (0x0181u << 16) | (0x00u << 8) | 0x05u;
    config[0xf4 / 4] = 0xfffff000u;
    config[0xf8 / 4] = 0x00000000u;
    config[0xfc / 4] = 0x00000009u;

    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(!report.msi.valid,
          "a capability whose layout runs past the window must be reported as "
          "unreadable, never wrapped around to the header");
    CHECK(report.verdict == APPLE_BCM_MSI_VERDICT_NO_CAPABILITY,
          "and the verdict must say no usable MSI capability was found");
}

static void
TestCommandRegisterDecode(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    BuildBcm4388Config(config, 1, NTASI_DART_MSI_DOORBELL_IOVA, 0);
    /* Memory space + bus master + INTx disable, INTx status asserted. */
    config[1] = (0x0018u << 16) | 0x0406u;
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS,
                                   NTASI_DART_MSI_DOORBELL_IOVA,
                                   NTASI_AIC2_T6020_MSI_FIRST, &report) == 0,
          "parse must succeed");
    CHECK(report.memory_space_enabled, "command bit 1");
    CHECK(report.bus_master_enabled, "command bit 2");
    CHECK(report.intx_disabled, "command bit 10 must be set once MSI is armed");
    CHECK(report.intx_status_asserted, "status bit 3");
}

static void
TestNullArgumentsAreRefused(void)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report report;

    BuildBcm4388Config(config, 1, NTASI_DART_MSI_DOORBELL_IOVA, 0);
    CHECK(apple_bcm_msi_diag_parse(NULL, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS, 0, 0,
                                   &report) == -1,
          "NULL config is refused");
    CHECK(apple_bcm_msi_diag_parse(config, APPLE_BCM_MSI_DIAG_CONFIG_DWORDS, 0,
                                   0, NULL) == -1,
          "NULL report is refused");
}

static void
TestEveryVerdictHasTextAndAdvice(void)
{
    int verdict;

    for (verdict = APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE;
         verdict <= APPLE_BCM_MSI_VERDICT_ARMED; verdict++) {
        const char *text =
            apple_bcm_msi_verdict_text((enum apple_bcm_msi_verdict)verdict);
        const char *advice =
            apple_bcm_msi_verdict_advice((enum apple_bcm_msi_verdict)verdict);

        CHECK(text != NULL && text[0] != '\0' && strcmp(text, "unknown") != 0,
              "every verdict needs a stable grep token");
        CHECK(advice != NULL && strlen(advice) > 40,
              "every verdict needs a next action, not just a name");
    }
}

int
main(void)
{
    TestDisabledCapabilityIsTheGap();
    TestArmedAtDoorbellIova();
    TestForeignAddressIsCalledOut();
    TestUnknownExpectedAddressDoesNotJudge();
    TestZeroAddressIsItsOwnVerdict();
    TestThirtyTwoBitLayoutShiftsDataAndMask();
    TestAllOnesIsUnreadable();
    TestCapabilityLoopIsBounded();
    TestMsixIsReportedSeparately();
    TestTruncatedSnapshotIsRefusedNotGuessed();
    TestCapabilityNearTheTopOfTheWindowDoesNotWrap();
    TestCommandRegisterDecode();
    TestNullArgumentsAreRefused();
    TestEveryVerdictHasTextAndAdvice();

    if (g_failures != 0) {
        fprintf(stderr, "AppleBcmMsiDiagTests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmMsiDiagTests: all tests passed\n");
    return 0;
}
