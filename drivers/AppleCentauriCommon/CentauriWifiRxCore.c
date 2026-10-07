/* SPDX-License-Identifier: GPL-2.0-only */
/* Port of the Alpha RX slice contract in Linux centauri_wifi.c:data_rx_frame.
 * Keep firmware framing in the backend; Windows receives ordinary Ethernet.
 */
#include "CentauriWifiRxCore.h"
int CenWifiRxFrame(const uint8_t *Packet, size_t Capacity,
                   uint32_t CompletionLength, uint32_t Footer,
                   struct cen_wifi_rx_frame *Frame)
{
    const uint32_t padding = (Footer >> 12) & 15u;
    size_t offset = padding, length;
    if (!Packet || !Frame || !(Footer & (1u << 7)) ||
        CompletionLength > Capacity || CompletionLength < padding + 14u)
        return 0;
    if (Footer & (1u << 24)) {
        if (Capacity < 4) return 0;
        offset = (uint32_t)Packet[2] | ((uint32_t)Packet[3] << 8);
    }
    /* Native27's extended prefix changes the offset, not this subtraction.
     * The reported length does not include that whole extended prefix. */
    length = CompletionLength - padding;
    if (offset > Capacity || length > Capacity - offset) return 0;
    Frame->Offset = offset;
    Frame->Length = length;
    return 1;
}
