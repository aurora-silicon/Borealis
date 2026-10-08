/* SPDX-License-Identifier: MIT */
#include "../WifiBss.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t rsn[] = {
    1,0, 0,15,172,4, 1,0, 0,15,172,4, 1,0, 0,15,172,2, 0x80,0
};
static size_t append(uint8_t *frame, size_t used, uint8_t tag,
                     const uint8_t *bytes, size_t size)
{
    assert(size <= 255 && used + size + 2 <= 1024);
    frame[used] = tag; frame[used + 1] = (uint8_t)size;
    memcpy(frame + used + 2, bytes, size);
    return used + size + 2;
}
static size_t beacon(uint8_t *frame)
{
    static const uint8_t ssid[] = {'t','e','s','t'};
    static const uint8_t channel[] = {36};
    static const uint8_t bssid[] = {2,0,0,0,0,1};
    size_t size = 36;
    memset(frame, 0, 1024); frame[0] = 0x80;
    memcpy(frame + 16, bssid, 6); frame[32] = 100; frame[34] = 0x11;
    size = append(frame, size, 0, ssid, sizeof(ssid));
    size = append(frame, size, 3, channel, sizeof(channel));
    return append(frame, size, 48, rsn, sizeof(rsn));
}
static void rejected(const uint8_t *frame, size_t size)
{
    struct apple_wifi_bss_view view, before;
    memset(&view, 0xa5, sizeof(view)); before = view;
    assert(!AppleWifiParseBssFrame(frame, size, -55, &view));
    assert(memcmp(&view, &before, sizeof(view)) == 0);
}
int main(void)
{
    uint8_t frame[1024], copy[1024], bytes[255];
    struct apple_wifi_bss_view view;
    size_t size = beacon(frame), i;
    assert(AppleWifiParseBssFrame(frame, size, -55, &view));
    assert(view.Body == frame + 24 && view.BodyLength == size - 24);
    assert(view.SsidLength == 4 && !memcmp(view.Ssid, "test", 4));
    assert(view.Bssid[0] == 2 && view.Bssid[5] == 1);
    assert(view.Channel == 36 && view.BandGhz == 5 && view.RssiDbm == -55);
    assert(view.BeaconInterval == 100 && view.Capabilities == 0x11);
    assert(view.Wpa2PskCcmp && view.RsnCapabilities == 0x80 && !view.ProbeResponse);
    frame[0] = 0x50;
    assert(AppleWifiParseBssFrame(frame, size, -91, &view) && view.ProbeResponse);
    rejected(NULL, size); assert(!AppleWifiParseBssFrame(frame, size, -55, NULL));
    for (i = 0; i < 36; ++i) rejected(frame, i);
    /* Complete IE boundaries are legal shorter frames; every partial IE is not. */
    for (i = 37; i < 42; ++i) rejected(frame, i);
    rejected(frame, 43); rejected(frame, 44);
    for (i = 46; i < size; ++i) rejected(frame, i);
    frame[size] = 0; rejected(frame, size + 1);
    frame[0] = 0x81; rejected(frame, size); frame[0] = 0x08; rejected(frame, size);
    frame[0] = 0x80; frame[1] = 4; rejected(frame, size);
    frame[1] = 0; frame[22] = 1; rejected(frame, size); frame[22] = 0;
    memcpy(copy, frame, size);
    /* Invalid RSN list counts never turn a partial match into WPA2 support. */
    frame[45 + 2 + 6] = 0xff; frame[45 + 2 + 7] = 0xff;
    assert(AppleWifiParseBssFrame(frame, size, -55, &view) && !view.Wpa2PskCcmp);
    memcpy(frame, copy, size);
    rejected(frame, append(frame, size, 48, rsn, sizeof(rsn)));
    memcpy(frame, copy, size);
    rejected(frame, append(frame, size, 0, (const uint8_t *)"different", 9));
    memcpy(frame, copy, size); bytes[0] = 1;
    rejected(frame, append(frame, size, 61, bytes, 1));
    memcpy(frame, copy, size); memset(bytes, 0x7f, sizeof(bytes));
    i = append(frame, size, 221, bytes, sizeof(bytes));
    assert(AppleWifiParseBssFrame(frame, i, -55, &view));
    assert(view.BodyLength == i - 24 && !memcmp(view.Body, frame + 24, i - 24));
    /* Hidden SSIDs must remain visible to the OS; the maximum legal SSID is
     * 32 arbitrary bytes, not a C string. Reject an overlong on-air SSID. */
    memcpy(frame, copy, 36);
    i = append(frame, 36, 0, bytes, 0);
    bytes[0] = 1;
    i = append(frame, i, 3, bytes, 1);
    assert(AppleWifiParseBssFrame(frame, i, -70, &view));
    assert(view.SsidLength == 0 && view.Channel == 1 && view.BandGhz == 2);
    memset(bytes, 0, 33);
    bytes[31] = 0xff;
    i = append(frame, 36, 0, bytes, 32);
    bytes[0] = 11;
    i = append(frame, i, 3, bytes, 1);
    assert(AppleWifiParseBssFrame(frame, i, -70, &view));
    assert(view.SsidLength == 32 && view.Ssid[0] == 0 && view.Ssid[31] == 0xff);
    i = append(frame, 36, 0, bytes, 33);
    i = append(frame, i, 3, bytes, 1);
    rejected(frame, i);
    /* Exercise arbitrary on-air bytes and every buffer length under sanitizers. */
    {
        uint32_t state = 0x2d371;
        unsigned trial;
        for (trial = 0; trial < 10000; ++trial) {
            size_t length = trial % sizeof(frame);
            for (i = 0; i < length; ++i) {
                state = state * 1664525u + 1013904223u;
                frame[i] = (uint8_t)(state >> 24);
            }
            if (AppleWifiParseBssFrame(frame, length, -55, &view)) {
                assert(view.Body >= frame && view.BodyLength <= length);
                assert(view.Body + view.BodyLength == frame + length);
                assert(view.Ssid >= frame && view.Ssid + view.SsidLength <= frame + length);
            }
        }
    }
    puts("Wi-Fi BSS body, security and malformed-frame checks passed");
    return 0;
}
