/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_MSI_DIAG_H
#define APPLE_BCM_MSI_DIAG_H

/*
 * ===========================================================================
 * One-boot MSI diagnosis for the BCM4388's two PCI functions
 * ===========================================================================
 *
 * The problem this exists to answer, exactly:
 *
 *   The kernel-side MSI gate on this platform is OPEN (measured at a bugcheck
 *   hold: HalpMsiLinesRegistered=1, HalpInterruptMsiOverrideFlags=0,
 *   HalpInterruptMsiSupported=1, from the HAL extension's own Type==7 line
 *   registration for AIC lines [1672,1704)). And yet all 32 MSI lines read
 *   masked and no devnode carried message-interrupt vector data. Nothing had
 *   ever REQUESTED a message interrupt.
 *
 * "Did anything request one?" is not answerable from the driver's own opinion
 * of what it asked for. It is answerable from ONE place that cannot lie: the
 * endpoint's own PCI MSI capability. Windows' PCI bus driver, and nothing
 * else, owns that capability. Concretely:
 *
 *   - If MSI Enable (capability control bit 0) is 0, pci.sys never programmed
 *     a message interrupt into this function. The request never happened, no
 *     matter what the driver believes it asked for or what IoConnectInterruptEx
 *     returned. (IoConnectInterruptEx silently degrades to a LINE interrupt
 *     when message-based connect fails and the caller -- which for a KMDF
 *     driver is KMDF itself -- supplied a FallBackServiceRoutine. The only
 *     in-band trace is the rewritten params->Version, which a KMDF client
 *     never sees. The MSI Enable bit does not have that problem.)
 *
 *   - If MSI Enable is 1, the request DID happen and the HAL DID allocate a
 *     line: MessageAddress and MessageData were written by pci.sys from the
 *     values HalpAllocateMsiLines returned. Then the question becomes delivery,
 *     and the programmed address is the thing to check.
 *
 * The address check is the second reason this file exists, and it is specific
 * to this machine. The endpoint sits behind an Apple DART. An MSI is an
 * ordinary posted memory write issued BY THE ENDPOINT, so it is translated by
 * the DART like any other DMA. The address programmed into the capability must
 * therefore be the IOVA at which the AIC MSI doorbell is mapped in the SID-1
 * domain -- not the doorbell's physical address. Two independent pieces of
 * this stack have to agree on that number:
 *
 *   drivers/AppleAic/aic2_platform.h  NTASI_AIC2_T6020_MSI_ADDRESS = 0xfffff000
 *       what the HAL extension publishes in INTERRUPT_LINE_INITIALIZATION_BLOCK
 *       .MsiAddress, and therefore what pci.sys writes into the endpoint.
 *
 *   drivers/AppleDart/AppleDartRuntimeCore.h
 *                                     NTASI_DART_MSI_DOORBELL_IOVA = 0xfffff000
 *       the IOVA whose PTE the DART runtime installs pointing at the doorbell,
 *       and what AppleDart reports to each client as msi_doorbell_iova.
 *
 * If those two ever drift, MSI writes fault in the DART and are silently
 * dropped: the device thinks it signalled, the HAL never sees a line, and the
 * driver reports a timeout that looks exactly like dead firmware. So the
 * runtime check here compares the address pci.sys actually programmed against
 * the msi_doorbell_iova the DART provider actually reported for THIS boot, and
 * says so in one line. Nothing is inferred from a compile-time constant.
 *
 * ===========================================================================
 * Purity
 * ===========================================================================
 *
 * Everything below is portable C operating on a snapshot of configuration
 * space that the caller has already read (256 bytes == 64 dwords, little
 * endian, exactly as PCI defines it). No WDM, no WDF, no MMIO. That is what
 * lets the capability walk, the 64-bit/masking layout arithmetic and the
 * verdict table be covered by host tests instead of being first executed on
 * the one machine that can run them.
 */

#include <stddef.h>
#include <stdint.h>

/* A full type-0 configuration header plus capability space. */
#define APPLE_BCM_MSI_DIAG_CONFIG_DWORDS 64u
#define APPLE_BCM_MSI_DIAG_CONFIG_BYTES (APPLE_BCM_MSI_DIAG_CONFIG_DWORDS * 4u)

/*
 * The HAL extension's published GsiBase for the T6020 MSI bank, mirrored here
 * rather than included. drivers/AppleAic/aic2_platform.h drags in the whole
 * CSRT parsing surface, which a radio driver has no business linking, but the
 * mirror is not allowed to drift: AppleBcmMsiDiagTests.c includes both headers
 * and _Static_asserts them equal, so changing one alone breaks the build.
 */
#define NTASI_APPLE_BCM_MSI_AIC_LINE_BASE 1672u
#define NTASI_APPLE_BCM_MSI_AIC_LINE_COUNT 32u

/*
 * The IOVA the AIC MSI doorbell must be reachable at from inside the SID-1
 * domain. Mirrored from the same two places for the same reason, and covered
 * by the same _Static_assert: NTASI_AIC2_T6020_MSI_ADDRESS (what the HAL
 * publishes, so what pci.sys writes into the endpoint) and
 * NTASI_DART_MSI_DOORBELL_IOVA (what the DART maps). This build's copy exists
 * so a driver can notice at run time that the provider it is talking to
 * reports something else, which is the one drift that silently drops every
 * message.
 */
#define NTASI_APPLE_BCM_MSI_DOORBELL_IOVA 0xfffff000ull

#define APPLE_BCM_PCI_CAP_ID_MSI 0x05u
#define APPLE_BCM_PCI_CAP_ID_MSIX 0x11u

/* PCI command register bits that matter to interrupt delivery. */
#define APPLE_BCM_PCI_COMMAND_MEMORY_SPACE 0x0002u
#define APPLE_BCM_PCI_COMMAND_BUS_MASTER 0x0004u
#define APPLE_BCM_PCI_COMMAND_INTX_DISABLE 0x0400u
#define APPLE_BCM_PCI_STATUS_INTX_ASSERTED 0x0008u
#define APPLE_BCM_PCI_STATUS_CAP_LIST 0x0010u

struct apple_bcm_msi_capability {
    int valid;   /* the capability was found and fully readable */
    uint8_t offset;
    uint16_t control;
    int enabled;              /* control bit 0 -- pci.sys armed this function */
    int address_64;           /* control bit 7 */
    int per_vector_masking;   /* control bit 8 */
    uint8_t multiple_capable; /* log2 of messages the function can request */
    uint8_t multiple_enabled; /* log2 of messages actually granted */
    uint64_t address;
    uint16_t data;
    uint32_t mask_bits;    /* only meaningful when per_vector_masking */
    uint32_t pending_bits; /* only meaningful when per_vector_masking */
};

struct apple_bcm_msix_capability {
    int valid;
    uint8_t offset;
    uint16_t control;
    int enabled;         /* control bit 15 */
    int function_masked; /* control bit 14 */
    uint16_t table_size; /* encoded value + 1 */
};

enum apple_bcm_msi_verdict {
    /* The snapshot itself is not a PCI header (all-ones, or truncated). */
    APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE = 0,
    /* No MSI capability at all: nothing can ever request a message here. */
    APPLE_BCM_MSI_VERDICT_NO_CAPABILITY,
    /* The capability exists and pci.sys left it disabled: the PnP request for
     * a message interrupt never happened, or happened and failed. */
    APPLE_BCM_MSI_VERDICT_NOT_ENABLED,
    /* Enabled with a zero address: armed against nothing. */
    APPLE_BCM_MSI_VERDICT_ENABLED_NO_ADDRESS,
    /* Enabled, but not at the IOVA the DART maps the doorbell at: every
     * message will fault in the DART and be dropped. */
    APPLE_BCM_MSI_VERDICT_ENABLED_FOREIGN_ADDRESS,
    /* Enabled at the expected doorbell IOVA. Delivery is now the only
     * remaining question. */
    APPLE_BCM_MSI_VERDICT_ARMED,
};

struct apple_bcm_msi_report {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t command;
    uint16_t status;
    int memory_space_enabled;
    int bus_master_enabled;
    int intx_disabled;
    int intx_status_asserted;
    int capability_list_present;

    struct apple_bcm_msi_capability msi;
    struct apple_bcm_msix_capability msix;

    enum apple_bcm_msi_verdict verdict;

    /* Echo of what the caller said to expect, so the log line is
     * self-contained. Zero means "the caller did not know". */
    uint64_t expected_address;
    /* Derived only when verdict == ARMED and the caller supplied a nonzero
     * line base: the AIC line the HAL must have allocated, which is
     * MsiData + bitmapIndex with MsiData == 0, i.e. base + data. */
    uint32_t derived_aic_line;
    int derived_aic_line_valid;
};

/*
 * Parse a configuration-space snapshot.
 *
 * Config          -- Dwords dwords read from offset 0, little endian.
 * Dwords          -- how many were actually read; fewer than 16 is refused.
 * ExpectedAddress -- the msi_doorbell_iova the DART provider reported for this
 *                    boot, or 0 if no provider answered (in which case the
 *                    address is reported but not judged).
 * LineBase        -- the HAL extension's published GSI base for the MSI bank,
 *                    or 0 to skip the AIC line derivation.
 *
 * Returns 0 on success and -1 if Report or Config is NULL. A snapshot that is
 * not a usable PCI header is still a success: it yields the
 * CONFIG_UNREADABLE verdict, which is itself the answer.
 */
int apple_bcm_msi_diag_parse(const uint32_t *Config, size_t Dwords,
                             uint64_t ExpectedAddress, uint32_t LineBase,
                             struct apple_bcm_msi_report *Report);

/* Short stable token for the verdict, suitable for grepping a serial log. */
const char *apple_bcm_msi_verdict_text(enum apple_bcm_msi_verdict Verdict);

/*
 * The one sentence a hardware session needs in order to know what to do next.
 * Deliberately prescriptive: a verdict with no next action is not a diagnosis.
 */
const char *apple_bcm_msi_verdict_advice(enum apple_bcm_msi_verdict Verdict);

#endif
