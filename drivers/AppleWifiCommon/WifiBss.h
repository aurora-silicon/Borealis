/* SPDX-License-Identifier: MIT */
#ifndef APPLE_WIFI_BSS_H
#define APPLE_WIFI_BSS_H
#include <stddef.h>
#include <stdint.h>

/* Hardware-independent input for the Windows scan frontend. The pointers are
 * borrowed only for the duration of a backend's scan notification. Body starts
 * at the timestamp, not the MAC header: this is the WiFiCx beacon/probe TLV
 * contract used by the working M2 frontend. No firmware pointer is retained. */
struct apple_wifi_bss_view {
    const uint8_t *Body;
    size_t BodyLength;
    const uint8_t *Ssid;
    uint8_t SsidLength;
    uint8_t Bssid[6];
    uint8_t Channel;
    uint8_t BandGhz;
    int32_t RssiDbm;
    uint16_t BeaconInterval;
    uint16_t Capabilities;
    uint16_t RsnCapabilities;
    uint8_t ProbeResponse;
    uint8_t Wpa2PskCcmp;
};

typedef void (*apple_wifi_bss_sink)(void *Context,
                                  const struct apple_wifi_bss_view *View);

/* Frame is a complete beacon/probe response without FCS. Validate every IE
 * boundary before exposing any view. Output is unchanged on malformed input.
 * Channel discovery currently covers the DS/HT 2.4/5-GHz formats; a backend
 * must not use this parser to infer 6-GHz support from a channel number. */
int AppleWifiParseBssFrame(const uint8_t *Frame, size_t Length, int32_t RssiDbm,
                          struct apple_wifi_bss_view *View);
#endif
