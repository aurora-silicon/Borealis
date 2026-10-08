/* SPDX-License-Identifier: MIT */
#include "WifiBss.h"
#include <string.h>

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static int suite(const uint8_t *p, uint8_t type)
{
    return p[0] == 0 && p[1] == 15 && p[2] == 172 && p[3] == type;
}

/* Preserve the legacy manual-connect selector without allowing a truncated
 * pairwise/AKM list, or two different RSN elements, to combine into support. */
static int psk_ccmp(const uint8_t *p, size_t size, uint16_t *capabilities)
{
    size_t pos = 8, i;
    uint16_t count;
    int ccmp = 0, psk = 0;
    if (size < 8 || le16(p) != 1 || !suite(p + 2, 4))
        return 0;
    count = le16(p + 6);
    if (!count || count > (size - pos) / 4)
        return 0;
    for (i = 0; i < count; ++i, pos += 4)
        ccmp |= suite(p + pos, 4);
    if (size - pos < 2)
        return 0;
    count = le16(p + pos);
    pos += 2;
    if (!count || count > (size - pos) / 4)
        return 0;
    for (i = 0; i < count; ++i, pos += 4)
        psk |= suite(p + pos, 2);
    if (size - pos == 1)
        return 0;
    *capabilities = size - pos >= 2 ? le16(p + pos) : 0;
    return ccmp && psk;
}

int AppleWifiParseBssFrame(const uint8_t *frame, size_t length, int32_t rssi,
                          struct apple_wifi_bss_view *view)
{
    struct apple_wifi_bss_view result;
    size_t pos = 36;
    uint16_t control;
    int haveSsid = 0, haveRsn = 0;
    if (!frame || !view || length < 36)
        return 0;
    control = le16(frame);
    if ((control & 0x00ff) != 0x0080 && (control & 0x00ff) != 0x0050)
        return 0;
    /* Management frames with DS bits or fragmentation are not complete BSS
     * frames. The caller supplies a bounded completed frame, never fragments. */
    if (control & 0x0700 || (le16(frame + 22) & 15))
        return 0;
    memset(&result, 0, sizeof(result));
    result.Body = frame + 24;
    result.BodyLength = length - 24;
    result.RssiDbm = rssi;
    result.ProbeResponse = (uint8_t)((control & 0x00ff) == 0x0050);
    result.BeaconInterval = le16(frame + 32);
    result.Capabilities = le16(frame + 34);
    memcpy(result.Bssid, frame + 16, sizeof(result.Bssid));
    while (pos < length) {
        const uint8_t *ie;
        size_t bytes;
        if (length - pos < 2)
            return 0;
        bytes = frame[pos + 1];
        if (bytes > length - pos - 2)
            return 0;
        ie = frame + pos + 2;
        switch (frame[pos]) {
        case 0:
            if (haveSsid || bytes > 32)
                return 0;
            haveSsid = 1;
            result.Ssid = ie;
            result.SsidLength = (uint8_t)bytes;
            break;
        case 3:
        case 61:
            if (!bytes || (result.Channel && result.Channel != ie[0]))
                return 0;
            result.Channel = ie[0];
            break;
        case 48:
            if (haveRsn)
                return 0;
            haveRsn = 1;
            result.Wpa2PskCcmp = (uint8_t)psk_ccmp(ie, bytes, &result.RsnCapabilities);
            break;
        default:
            break;
        }
        pos += bytes + 2;
    }
    if (!haveSsid || !result.Channel)
        return 0;
    result.BandGhz = result.Channel <= 14 ? 2 : 5;
    *view = result;
    return 1;
}
