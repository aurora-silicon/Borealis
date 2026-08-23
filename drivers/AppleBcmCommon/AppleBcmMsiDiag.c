/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "AppleBcmMsiDiag.h"

/*
 * Capability-list walk. Bounded three ways, because a wedged link returns
 * all-ones and an all-ones "next pointer" walks forever:
 *   - the pointer must land inside the snapshot we were given,
 *   - it must be dword-aligned and >= 0x40 (capabilities may not overlap the
 *     mandatory header),
 *   - and at most 48 capabilities are visited (there is room for far fewer in
 *     256 bytes, so this can only ever fire on a corrupt list).
 */
#define APPLE_BCM_MSI_DIAG_MAX_CAPS 48u

static uint32_t AppleBcmMsiDiagDword(const uint32_t *Config, size_t Dwords,
                                     size_t Index, int *Ok)
{
    if (Index >= Dwords) {
        *Ok = 0;
        return 0;
    }
    return Config[Index];
}

/*
 * Byte offsets are carried as unsigned, never as uint8_t. A capability sitting
 * near the top of the 256-byte window plus a 64-bit-address, per-vector-mask
 * MSI layout reaches offset+20, which would wrap a uint8_t back to the
 * beginning of the header and silently read the vendor ID as a message
 * address. Wrapping is not possible here, and anything past the snapshot is
 * refused by AppleBcmMsiDiagDword rather than aliased.
 */
static uint32_t AppleBcmMsiDiagAt(const uint32_t *Config, size_t Dwords,
                                  unsigned ByteOffset, int *Ok)
{
    if (ByteOffset >= APPLE_BCM_MSI_DIAG_CONFIG_BYTES) {
        *Ok = 0;
        return 0;
    }
    return AppleBcmMsiDiagDword(Config, Dwords, (size_t)ByteOffset / 4u, Ok);
}

static void AppleBcmMsiDiagParseMsi(const uint32_t *Config, size_t Dwords,
                                    unsigned Offset,
                                    struct apple_bcm_msi_capability *Msi)
{
    int ok = 1;
    uint32_t head = AppleBcmMsiDiagAt(Config, Dwords, Offset, &ok);
    uint16_t control;
    uint32_t addressLow;
    uint32_t addressHigh = 0;
    uint32_t dataDword;
    unsigned dataOffset;

    if (!ok)
        return;

    control = (uint16_t)((head >> 16) & 0xffffu);
    Msi->offset = (uint8_t)Offset;
    Msi->control = control;
    Msi->enabled = (control & 0x0001u) != 0;
    Msi->multiple_capable = (uint8_t)((control >> 1) & 0x7u);
    Msi->multiple_enabled = (uint8_t)((control >> 4) & 0x7u);
    Msi->address_64 = (control & 0x0080u) != 0;
    Msi->per_vector_masking = (control & 0x0100u) != 0;

    addressLow = AppleBcmMsiDiagAt(Config, Dwords, Offset + 4u, &ok);
    if (Msi->address_64) {
        addressHigh = AppleBcmMsiDiagAt(Config, Dwords, Offset + 8u, &ok);
        dataOffset = Offset + 12u;
    } else {
        dataOffset = Offset + 8u;
    }
    dataDword = AppleBcmMsiDiagAt(Config, Dwords, dataOffset, &ok);
    if (!ok)
        return;

    /*
     * Message Address is dword-aligned by the spec, so its low two bits are
     * reserved-zero rather than address bits. They are masked off instead of
     * being reported as part of the address, so a comparison against the DART
     * doorbell IOVA cannot fail on a reserved bit.
     */
    Msi->address = ((uint64_t)addressHigh << 32) | (uint64_t)(addressLow & ~3u);
    Msi->data = (uint16_t)(dataDword & 0xffffu);

    if (Msi->per_vector_masking) {
        unsigned maskOffset = dataOffset + 4u;

        Msi->mask_bits = AppleBcmMsiDiagAt(Config, Dwords, maskOffset, &ok);
        Msi->pending_bits =
            AppleBcmMsiDiagAt(Config, Dwords, maskOffset + 4u, &ok);
        if (!ok)
            return;
    }
    Msi->valid = 1;
}

static void AppleBcmMsiDiagParseMsix(const uint32_t *Config, size_t Dwords,
                                     unsigned Offset,
                                     struct apple_bcm_msix_capability *Msix)
{
    int ok = 1;
    uint32_t head = AppleBcmMsiDiagAt(Config, Dwords, Offset, &ok);
    uint16_t control;

    if (!ok)
        return;
    control = (uint16_t)((head >> 16) & 0xffffu);
    Msix->offset = (uint8_t)Offset;
    Msix->control = control;
    Msix->enabled = (control & 0x8000u) != 0;
    Msix->function_masked = (control & 0x4000u) != 0;
    Msix->table_size = (uint16_t)((control & 0x07ffu) + 1u);
    Msix->valid = 1;
}

int apple_bcm_msi_diag_parse(const uint32_t *Config, size_t Dwords,
                             uint64_t ExpectedAddress, uint32_t LineBase,
                             struct apple_bcm_msi_report *Report)
{
    uint32_t identity;
    uint32_t commandStatus;
    uint32_t capabilityPointerDword;
    uint8_t pointer;
    unsigned visited;
    size_t index;

    if (Config == NULL || Report == NULL)
        return -1;

    for (index = 0; index < sizeof(*Report); index++)
        ((unsigned char *)Report)[index] = 0;
    Report->expected_address = ExpectedAddress;
    Report->verdict = APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE;

    /* Sixteen dwords is the whole mandatory type-0 header; less than that is
     * not a snapshot we can reason about at all. */
    if (Dwords < 16u)
        return 0;

    identity = Config[0];
    if (identity == 0xffffffffu || (identity & 0xffffu) == 0xffffu ||
        (identity & 0xffffu) == 0x0000u)
        return 0;

    Report->vendor_id = (uint16_t)(identity & 0xffffu);
    Report->device_id = (uint16_t)((identity >> 16) & 0xffffu);

    commandStatus = Config[1];
    Report->command = (uint16_t)(commandStatus & 0xffffu);
    Report->status = (uint16_t)((commandStatus >> 16) & 0xffffu);
    Report->memory_space_enabled =
        (Report->command & APPLE_BCM_PCI_COMMAND_MEMORY_SPACE) != 0;
    Report->bus_master_enabled =
        (Report->command & APPLE_BCM_PCI_COMMAND_BUS_MASTER) != 0;
    Report->intx_disabled =
        (Report->command & APPLE_BCM_PCI_COMMAND_INTX_DISABLE) != 0;
    Report->intx_status_asserted =
        (Report->status & APPLE_BCM_PCI_STATUS_INTX_ASSERTED) != 0;
    Report->capability_list_present =
        (Report->status & APPLE_BCM_PCI_STATUS_CAP_LIST) != 0;

    Report->verdict = APPLE_BCM_MSI_VERDICT_NO_CAPABILITY;
    if (!Report->capability_list_present)
        return 0;

    capabilityPointerDword = Config[13]; /* byte offset 0x34 */
    pointer = (uint8_t)(capabilityPointerDword & 0xfcu);

    for (visited = 0; visited < APPLE_BCM_MSI_DIAG_MAX_CAPS; visited++) {
        uint32_t head;
        uint8_t identifier;
        uint8_t next;
        int ok = 1;

        if (pointer < 0x40u)
            break;
        head = AppleBcmMsiDiagAt(Config, Dwords, pointer, &ok);
        if (!ok || head == 0xffffffffu)
            break;
        identifier = (uint8_t)(head & 0xffu);
        next = (uint8_t)((head >> 8) & 0xfcu);

        if (identifier == APPLE_BCM_PCI_CAP_ID_MSI && !Report->msi.valid)
            AppleBcmMsiDiagParseMsi(Config, Dwords, pointer, &Report->msi);
        else if (identifier == APPLE_BCM_PCI_CAP_ID_MSIX && !Report->msix.valid)
            AppleBcmMsiDiagParseMsix(Config, Dwords, pointer, &Report->msix);

        if (next == pointer)
            break; /* self-referential list */
        pointer = next;
    }

    if (!Report->msi.valid)
        return 0;

    if (!Report->msi.enabled) {
        Report->verdict = APPLE_BCM_MSI_VERDICT_NOT_ENABLED;
        return 0;
    }
    if (Report->msi.address == 0) {
        Report->verdict = APPLE_BCM_MSI_VERDICT_ENABLED_NO_ADDRESS;
        return 0;
    }
    if (ExpectedAddress != 0 && Report->msi.address != ExpectedAddress) {
        Report->verdict = APPLE_BCM_MSI_VERDICT_ENABLED_FOREIGN_ADDRESS;
        return 0;
    }

    Report->verdict = APPLE_BCM_MSI_VERDICT_ARMED;
    if (LineBase != 0) {
        Report->derived_aic_line = LineBase + (uint32_t)Report->msi.data;
        Report->derived_aic_line_valid = 1;
    }
    return 0;
}

const char *apple_bcm_msi_verdict_text(enum apple_bcm_msi_verdict Verdict)
{
    switch (Verdict) {
    case APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE:
        return "config-unreadable";
    case APPLE_BCM_MSI_VERDICT_NO_CAPABILITY:
        return "no-msi-capability";
    case APPLE_BCM_MSI_VERDICT_NOT_ENABLED:
        return "msi-not-enabled";
    case APPLE_BCM_MSI_VERDICT_ENABLED_NO_ADDRESS:
        return "msi-enabled-zero-address";
    case APPLE_BCM_MSI_VERDICT_ENABLED_FOREIGN_ADDRESS:
        return "msi-enabled-foreign-address";
    case APPLE_BCM_MSI_VERDICT_ARMED:
        return "msi-armed";
    }
    return "unknown";
}

const char *apple_bcm_msi_verdict_advice(enum apple_bcm_msi_verdict Verdict)
{
    switch (Verdict) {
    case APPLE_BCM_MSI_VERDICT_CONFIG_UNREADABLE:
        return "configuration space did not read back as a PCI header. Either "
               "BUS_INTERFACE_STANDARD is not routed to this function or the "
               "link is down; nothing below this line is trustworthy";
    case APPLE_BCM_MSI_VERDICT_NO_CAPABILITY:
        return "this function exposes no MSI capability, so no message "
               "interrupt can ever be requested for it. Re-read the capability "
               "list; the BCM4388 is known to expose MSI at config 0x58";
    case APPLE_BCM_MSI_VERDICT_NOT_ENABLED:
        return "pci.sys never armed MSI on this function. THIS is the gap: the "
               "PnP request for a message interrupt either was never made or "
               "failed. Check that the device's Interrupt Management\\"
               "MessageSignaledInterruptProperties\\MSISupported is 1 in the "
               "live registry (the INF sets it, but only for the install "
               "section that actually matched), that the assigned interrupt "
               "resource below carries CM_RESOURCE_INTERRUPT_MESSAGE, and that "
               "the HAL extension registered its Type==7 line record for AIC "
               "[1672,1704)";
    case APPLE_BCM_MSI_VERDICT_ENABLED_NO_ADDRESS:
        return "MSI is enabled but the message address is zero, so every "
               "message is written to address 0. The HAL allocated a line "
               "without publishing MsiAddress; check the extension's "
               "INTERRUPT_LINE_INITIALIZATION_BLOCK";
    case APPLE_BCM_MSI_VERDICT_ENABLED_FOREIGN_ADDRESS:
        return "MSI is enabled at an address the DART does not map for SID 1. "
               "Every message will fault in the DART and be dropped silently, "
               "which looks exactly like dead firmware. The HAL extension's "
               "published MsiAddress and AppleDart's msi_doorbell_iova must be "
               "the same number";
    case APPLE_BCM_MSI_VERDICT_ARMED:
        return "MSI is armed at the DART-mapped doorbell IOVA. If no interrupt "
               "still arrives, the remaining suspects are the APCIE port MSI "
               "decoder, the AIC line mask for the derived line, and the "
               "device's own interrupt mask -- not the request path";
    }
    return "unknown verdict";
}
