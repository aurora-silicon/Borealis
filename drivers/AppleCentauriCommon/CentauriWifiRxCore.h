/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CENTAURI_WIFI_RX_CORE_H
#define CENTAURI_WIFI_RX_CORE_H
#include <stddef.h>
#include <stdint.h>
struct cen_wifi_rx_frame {
    size_t Offset;
    size_t Length;
};
/* Decode the owned-buffer slice described by an Alpha RX completion.
 * Returns one for a deliverable Ethernet frame, zero for a recycled/dropped
 * completion. Output is unchanged on failure. Does not allocate or copy. */
int CenWifiRxFrame(const uint8_t *Packet, size_t Capacity,
                   uint32_t CompletionLength, uint32_t Footer,
                   struct cen_wifi_rx_frame *Frame);
#endif
