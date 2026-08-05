/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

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

static uint32_t
ReadLe32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/* AppleBcmWifiWdi.h is a Windows header, so the WDI layer's op-array bound is
 * restated here rather than included. If the two ever diverge the connect
 * builder's own MaxOps check is what refuses, and these tests would show it
 * as a zero return rather than a buffer overrun. */
#define TEST_CONNECT_MAX_OPS 8u

static uint16_t
ReadLe16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static void
TestOpenSequence(void)
{
    static const uint8_t ssid[] = "TestNet";
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
        0, ops, 8);

    CHECK(n == 5,
          "open-network sequence is infra,auth,wsec,wpa_auth,join (5 ops)");
    CHECK(ops[0].command == APPLE_BCM_WIFI_C_SET_INFRA &&
              ReadLe32(ops[0].payload) == 1,
          "op0 SET_INFRA=1");
    CHECK(ops[1].command == APPLE_BCM_WIFI_C_SET_AUTH &&
              ReadLe32(ops[1].payload) == 0,
          "op1 SET_AUTH=0 (open-system, even for WPA -- 4-way handshake "
          "does the real authentication)");
    CHECK(ops[2].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[2].payload) == 0,
          "op2 SET_WSEC=0 for an open network");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[3].payload, "wpa_auth") == 0 &&
              ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA_AUTH_DISABLED,
          "op3 wpa_auth iovar disabled for an open network");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "join") == 0,
          "op4 is the join iovar");
}

static void
TestWpa2PskSequence(void)
{
    static const uint8_t ssid[] = "HomeNetwork";
    static const uint8_t psk[] = "correcthorsebatterystaple";
    static const uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, bssid, 1, APPLE_BCM_WIFI_SECURITY_WPA2_PSK,
        psk, sizeof(psk) - 1, ops, 8);

    CHECK(n == 7,
          "wpa2-psk sequence is infra,auth,wsec,wpa_auth,sup_wpa,pmk,join "
          "(7 ops)");
    CHECK(ops[2].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[2].payload) == APPLE_BCM_WIFI_WSEC_AES_ENABLED,
          "op2 SET_WSEC enables AES for WPA2-PSK");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_VAR &&
              ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA2_AUTH_PSK,
          "op3 wpa_auth iovar set to WPA2_AUTH_PSK");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "sup_wpa") == 0,
          "op4 is the sup_wpa iovar (firmware supplicant offload)");
    CHECK(ops[5].command == APPLE_BCM_WIFI_C_SET_WSEC_PMK &&
              ops[5].payload_length == 132,
          "op5 is the direct SET_WSEC_PMK command with the fixed 132-byte "
          "brcmf_wsec_pmk_le layout");
    {
        uint16_t keyLen = (uint16_t)(ops[5].payload[0] | (ops[5].payload[1] << 8));
        CHECK(keyLen == sizeof(psk) - 1, "PMK key_len matches the PSK length");
        CHECK(memcmp(ops[5].payload + 4, psk, sizeof(psk) - 1) == 0,
              "PMK key bytes match the supplied PSK");
    }
    CHECK(ops[6].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[6].payload, "join") == 0,
          "op6 is the join iovar");
    {
        size_t joinNameLen = strlen("join") + 1;
        const uint8_t *body = ops[6].payload + joinNameLen;
        uint32_t ssidLen = ReadLe32(body);
        CHECK(ssidLen == sizeof(ssid) - 1, "join SSID length encoded");
        CHECK(memcmp(body + 4, ssid, sizeof(ssid) - 1) == 0,
              "join SSID bytes encoded");
        /* CORRECTED 0.32.0.0. This assertion used to read
         *     body + 4 + 32 + 1 + 16   == 53
         * which is the offset the OLD, DEFECTIVE builder wrote the BSSID to:
         * it omitted brcmf_join_scan_params_le's 3-byte PAD. The test agreed
         * with the code and both were wrong together, which is precisely how
         * a positional-layout bug survives a test suite. The correct offset
         * is 36 (ssid_le) + 20 (scan_le) == 56, and TestExtendedJoinLayout()
         * now pins every field rather than just this one. */
        CHECK(memcmp(body + 56, bssid, 6) == 0,
              "join BSSID bytes encoded at the assoc_params offset (56)");
    }
}

static void
TestWpa3SaeSequence(void)
{
    static const uint8_t ssid[] = "SecureNet";
    static const uint8_t psk[] = "a-strong-sae-password";
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA3_SAE,
        psk, sizeof(psk) - 1, ops, 8);

    CHECK(n == 6,
          "wpa3-sae sequence is infra,auth,wsec,wpa_auth,sae_password,join "
          "(6 ops)");
    CHECK(ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
              APPLE_BCM_WIFI_WPA3_AUTH_SAE_PSK,
          "op3 wpa_auth iovar set to WPA3_AUTH_SAE_PSK");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "sae_password") == 0,
          "op4 is the sae_password iovar");
}

static void
TestRejectsOverlongInputs(void)
{
    uint8_t bigSsid[64];
    uint8_t bigPsk[128];
    struct apple_bcm_wifi_iovar_op ops[8];

    memset(bigSsid, 'a', sizeof(bigSsid));
    memset(bigPsk, 'b', sizeof(bigPsk));

    CHECK(AppleBcmWifiBuildConnectSequence(bigSsid, sizeof(bigSsid), NULL, 0,
                                           APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
                                           0, ops, 8) == 0,
          "an over-length SSID is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(
              bigSsid, 4, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK, bigPsk,
              sizeof(bigPsk), ops, 8) == 0,
          "an over-length PSK is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(bigSsid, 4, NULL, 0,
                                           APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
                                           0, ops, 4) == 0,
          "too-small an Ops array is rejected");
}

static void
TestDisconnectOp(void)
{
    struct apple_bcm_wifi_iovar_op op;

    AppleBcmWifiBuildDisconnectOp(&op);
    CHECK(op.command == APPLE_BCM_WIFI_C_DISASSOC,
          "disconnect uses the direct DISASSOC command");
    CHECK(op.payload_length == 0, "disconnect carries no payload");
}

static void
FillEventHeader(uint8_t *buffer, uint32_t eventCode, uint32_t status)
{
    memset(buffer, 0, 80);
    buffer[19] = 0x00;
    buffer[20] = 0x10;
    buffer[21] = 0x18; /* Broadcom OUI */
    buffer[22] = 0x00;
    buffer[23] = 0x01; /* usr_subtype == BCMILCP_BCM_SUBTYPE_EVENT */
    buffer[28] = (uint8_t)(eventCode >> 24);
    buffer[29] = (uint8_t)(eventCode >> 16);
    buffer[30] = (uint8_t)(eventCode >> 8);
    buffer[31] = (uint8_t)(eventCode);
    buffer[32] = (uint8_t)(status >> 24);
    buffer[33] = (uint8_t)(status >> 16);
    buffer[34] = (uint8_t)(status >> 8);
    buffer[35] = (uint8_t)(status);
}

static void
TestEventParseLink(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK,
                    APPLE_BCM_WIFI_E_STATUS_SUCCESS);
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 1,
          "a well-formed LINK event parses");
    CHECK(event.event_code == APPLE_BCM_WIFI_EVENT_LINK,
          "event code decodes to LINK");
    CHECK(event.status == APPLE_BCM_WIFI_E_STATUS_SUCCESS,
          "event status decodes to SUCCESS");
}

static void
TestEventRejectsWrongOui(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    buffer[19] = 0x01; /* corrupt the OUI */
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a non-Broadcom OUI is rejected");
}

static void
TestEventRejectsTruncated(void)
{
    uint8_t buffer[40];
    struct apple_bcm_wifi_event event;

    memset(buffer, 0, sizeof(buffer));
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a buffer shorter than the fixed 72-byte header is rejected");
}

static void
TestEventRejectsOversizedDatalen(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    /* datalen field says more data follows than the buffer actually has. */
    buffer[47] = 0xff;
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a datalen exceeding the buffer is rejected");
}

/*
 * ==========================================================================
 * WPA2-PSK WITH THE HOST SUPPLICANT (0.32.0.0).
 * ==========================================================================
 *
 * Two properties are being pinned, and the second matters more than the
 * first: (a) the connect sequence tells firmware the cipher and AKM, and
 * (b) it NEVER hands over key material. A regression that reintroduced the
 * PMK would still associate on a test network and would silently defeat the
 * whole reason the host-supplicant model was chosen.
 */
static void
TestHostSupplicantConnectSequence(void)
{
    static const uint8_t ssid[] = { 'H', 'o', 'm', 'e' };
    static const uint8_t bssid[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t psk[8] = { 'p','a','s','s','w','o','r','d' };
    struct apple_bcm_wifi_iovar_op ops[TEST_CONNECT_MAX_OPS];
    size_t count;
    size_t i;
    int saw_sup_wpa_zero = 0;

    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), bssid, 1,
        APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, ops,
        TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "the host-supplicant connect sequence builds");

    for (i = 0; i < count; i++) {
        /* (b) THE PROPERTY THAT MATTERS. BRCMF_C_SET_WSEC_PMK is the only way
         * a passphrase reaches this chip, and it must not appear. */
        CHECK(ops[i].command != APPLE_BCM_WIFI_C_SET_WSEC_PMK,
              "no SET_WSEC_PMK op is emitted on the host-supplicant path");
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "sup_wpa", 8) == 0) {
            CHECK(ops[i].payload_length == 12u,
                  "sup_wpa carries a 4-byte value");
            CHECK(ReadLe32(&ops[i].payload[8]) == 0u,
                  "sup_wpa is written as 0, disabling the firmware "
                  "supplicant explicitly rather than by omission");
            saw_sup_wpa_zero = 1;
        }
    }
    CHECK(saw_sup_wpa_zero == 1,
          "sup_wpa=0 is present exactly because firmware state outlives one "
          "association");

    /* (a) the cipher and AKM still reach firmware. */
    {
        int saw_wsec = 0;
        int saw_wpa_auth = 0;

        for (i = 0; i < count; i++) {
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_WSEC) {
                CHECK(ReadLe32(&ops[i].payload[0]) ==
                          APPLE_BCM_WIFI_WSEC_AES_ENABLED,
                      "wsec selects AES/CCMP");
                saw_wsec = 1;
            }
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                memcmp(ops[i].payload, "wpa_auth", 9) == 0) {
                CHECK(ReadLe32(&ops[i].payload[9]) ==
                          APPLE_BCM_WIFI_WPA2_AUTH_PSK,
                      "wpa_auth selects WPA2-PSK");
                saw_wpa_auth = 1;
            }
        }
        CHECK(saw_wsec && saw_wpa_auth,
              "both the cipher and the AKM are programmed");
    }

    /* Handing this builder a passphrase is a caller bug and is refused, not
     * ignored: a PSK here would mean the WDI layer extracted key material
     * from a request that structurally cannot carry any. */
    CHECK(AppleBcmWifiBuildConnectSequence(
              ssid, sizeof(ssid), bssid, 1,
              APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, psk, sizeof(psk), ops,
              TEST_CONNECT_MAX_OPS) == 0,
          "supplying a PSK on the host-supplicant path is refused");

    /* The offloaded path is unchanged and still emits the PMK, so the two
     * models stay distinguishable rather than one quietly becoming the
     * other. */
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), bssid, 1, APPLE_BCM_WIFI_SECURITY_WPA2_PSK, psk,
        sizeof(psk), ops, TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "the offloaded sequence still builds");
    {
        int saw_pmk = 0;

        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_WSEC_PMK)
                saw_pmk = 1;
        CHECK(saw_pmk == 1,
              "the offloaded path still sends the PMK, so the contrast is "
              "preserved");
    }
}

/*
 * The wsec_key wire encoding. Every offset here is read positionally by
 * firmware out of a struct that is more padding than fields, so each one is
 * asserted individually rather than by comparing a whole blob.
 */
static void
TestAddCipherKeyOp(void)
{
    static const uint8_t ptk[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
    };
    static const uint8_t peer[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t rsc[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
    static const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
    static const uint8_t mcast_mac[6] = { 0x01, 0, 0, 0, 0, 1 };
    struct apple_bcm_wifi_iovar_op op;
    const uint8_t *key;

    /* ---- pairwise (PTK) ---- */
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, peer, NULL, 0, &op) == 1,
          "a pairwise CCMP key builds");
    CHECK(op.command == APPLE_BCM_WIFI_C_SET_VAR, "it is a SET_VAR iovar");
    CHECK(memcmp(op.payload, "wsec_key", 9) == 0, "the iovar is wsec_key");
    CHECK(op.payload_length == 9u + APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE,
          "the payload is the name plus a whole brcmf_wsec_key_le");
    key = op.payload + 9;
    CHECK(ReadLe32(&key[0]) == 0u, "index at +0");
    CHECK(ReadLe32(&key[4]) == 16u, "len at +4");
    CHECK(memcmp(&key[8], ptk, sizeof(ptk)) == 0, "data at +8");
    CHECK(ReadLe32(&key[112]) == APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
          "algo at +112 is CRYPTO_ALGO_AES_CCM");
    /* THE HALF THAT IS EASY TO GET WRONG: a pairwise key is NOT primary. */
    CHECK(ReadLe32(&key[116]) == 0u,
          "flags at +116 is 0 for a pairwise key -- BRCMF_PRIMARY_KEY here "
          "would install a key firmware never matches a unicast frame "
          "against");
    CHECK(memcmp(&key[156], peer, 6) == 0, "ea at +156 is the peer MAC");
    CHECK(ReadLe32(&key[132]) == 0u,
          "iv_initialized stays 0 when no RSC was supplied");

    /* ---- group (GTK), with an RSC ---- */
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              1, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, rsc, sizeof(rsc), &op) == 1,
          "a group CCMP key with an RSC builds and needs no peer MAC");
    key = op.payload + 9;
    CHECK(ReadLe32(&key[0]) == 1u, "the group key keeps its index");
    CHECK(ReadLe32(&key[116]) == APPLE_BCM_WIFI_PRIMARY_KEY,
          "flags at +116 is BRCMF_PRIMARY_KEY for a group key");
    {
        int all_zero = 1;
        int i;

        for (i = 0; i < 6; i++)
            if (key[156 + i] != 0)
                all_zero = 0;
        CHECK(all_zero == 1, "ea stays all-zero for a group key");
    }
    CHECK(ReadLe32(&key[132]) == 1u, "iv_initialized is set by an RSC");
    /* The byte order is neither plain LE nor plain BE over the six bytes;
     * it is exactly cfg80211.c:2603-2613. */
    CHECK(ReadLe32(&key[140]) == 0x06050403u, "rxiv.hi packs seq[5..2]");
    CHECK(ReadLe16(&key[144]) == 0x0201u, "rxiv.lo packs seq[1..0]");

    /* ---- refusals ---- */
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, NULL, NULL, 0, &op) == 0,
          "a pairwise key with no peer MAC is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, zero_mac, NULL, 0, &op) == 0,
          "a pairwise key with an all-zero peer MAC is refused, not silently "
          "turned into a group key");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, mcast_mac, NULL, 0, &op) == 0,
          "a pairwise key with a multicast peer MAC is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              APPLE_BCM_WIFI_MAX_DEFAULT_KEYS, ptk, sizeof(ptk),
              APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM, APPLE_BCM_WIFI_KEY_GROUP,
              NULL, NULL, 0, &op) == 0,
          "a key index at BRCMF_MAX_DEFAULT_KEYS is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, APPLE_BCM_WIFI_MAX_KEY_LEN + 1u,
              APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM, APPLE_BCM_WIFI_KEY_GROUP,
              NULL, NULL, 0, &op) == 0,
          "a key longer than WLAN_MAX_KEY_LEN is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, 0, APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL, 0, &op) == 0,
          "a zero-length key is refused (deletion is a different operation)");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_OFF,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL, 0, &op) == 0,
          "CRYPTO_ALGO_OFF is refused: it is a deletion, not an install");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), 99u, APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL,
              0, &op) == 0,
          "an unknown algorithm is refused rather than passed through");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, rsc, 5u, &op) == 0,
          "an RSC that is not exactly 6 bytes is refused");
}

/*
 * ==========================================================================
 * THE EXTENDED-JOIN WIRE LAYOUT (corrected 0.32.0.0).
 * ==========================================================================
 *
 * Firmware parses brcmf_ext_join_params_le positionally, so every offset is
 * asserted individually against the struct definitions in fwil_types.h rather
 * than by comparing a golden blob -- a golden blob would have happily
 * encoded the old, wrong layout too.
 *
 *   ssid_le  @ 0   36 = __le32 SSID_len + u8 SSID[32]
 *   scan_le  @ 36  20 = u8 scan_type + u8 PAD[3] + 4 * __le32
 *   assoc_le @ 56  12 = u8 bssid[6] + __le16 bssid_cnt + __le32 chanspec_num
 *   chanspec_list[1] @ 68
 *   total 70
 */
static void
TestExtendedJoinLayout(void)
{
    static const uint8_t ssid[] = { 'n', 'e', 't' };
    static const uint8_t bssid[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    struct apple_bcm_wifi_iovar_op ops[TEST_CONNECT_MAX_OPS];
    const uint8_t *b = NULL;
    size_t count;
    size_t i;

    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), bssid, 1, APPLE_BCM_WIFI_SECURITY_OPEN, NULL, 0,
        ops, TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "an open connect sequence builds");

    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0)
            b = ops[i].payload + 5;
    CHECK(b != NULL, "the sequence ends with a join iovar");
    if (b == NULL)
        return;

    /* THE SIZE. 65 was the pre-0.32.0.0 value and is the regression this
     * test exists to catch. */
    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0)
            CHECK(ops[i].payload_length == 5u + 70u,
                  "the join payload is the name plus a 70-byte "
                  "brcmf_ext_join_params_le, not the 65 bytes this driver "
                  "sent before the PAD and bssid_cnt were restored");

    CHECK(ReadLe32(&b[0]) == 3u, "SSID_len at +0");
    CHECK(memcmp(&b[4], ssid, 3) == 0, "SSID at +4");
    CHECK(b[36] == 0u, "scan_type at +36");
    CHECK(b[37] == 0u && b[38] == 0u && b[39] == 0u,
          "scan_le PAD[3] at +37 is present and zero -- omitting it shifted "
          "every following field three bytes early");
    CHECK(ReadLe32(&b[40]) == 0xffffffffu, "nprobes at +40");
    CHECK(ReadLe32(&b[44]) == 0xffffffffu, "active_time at +44");
    CHECK(ReadLe32(&b[48]) == 0xffffffffu, "passive_time at +48");
    CHECK(ReadLe32(&b[52]) == 0xffffffffu, "home_time at +52");
    CHECK(memcmp(&b[56], bssid, 6) == 0,
          "bssid at +56 -- this is where firmware reads it, and the old "
          "layout put it at +53");
    CHECK(ReadLe16(&b[62]) == 0u, "bssid_cnt at +62 is present and zero");
    CHECK(ReadLe32(&b[64]) == 0u, "chanspec_num at +64");

    /* Wildcard: brcmf_joinscan_set_bssid() uses the BROADCAST address for
     * "any BSS", never zeros -- a zero BSSID is a real address to the
     * matcher. */
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), NULL, 0, APPLE_BCM_WIFI_SECURITY_OPEN, NULL, 0,
        ops, TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "a wildcard connect sequence builds");
    b = NULL;
    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0)
            b = ops[i].payload + 5;
    CHECK(b != NULL, "the wildcard sequence ends with a join iovar");
    if (b != NULL)
        CHECK(b[56] == 0xffu && b[57] == 0xffu && b[58] == 0xffu &&
                  b[59] == 0xffu && b[60] == 0xffu && b[61] == 0xffu,
              "an absent BSSID is the broadcast address, not zeros");
}

/*
 * ==========================================================================
 * CHANSPEC DECODING -- BOTH ENCODINGS. (0.32.0.0, corrected second pass.)
 * ==========================================================================
 *
 * The first version of this decoder was written against brcmu_wifi.h's
 * WL_CHANSPEC_* block, which MIXES the two encodings. These tests exist
 * mainly to make that class of mistake impossible to repeat: the same bit
 * pattern means different things under D11N and D11AC, and every assertion
 * below names which encoding it is asserting under.
 */
static void
TestChanspecDecodeD11ac(void)
{
    struct apple_bcm_wifi_chanspec cs;
    const uint32_t ac = APPLE_BCM_WIFI_D11AC_IOTYPE;

    /* 2.4 GHz ch 6, 20 MHz: band 0x0000 | bw 0x1000 | chan 6. */
    CHECK(AppleBcmWifiDecodeChanspec(0x1006u, ac, &cs) == 1, "2G/20 decodes");
    CHECK(cs.channel == 6u && cs.band == APPLE_BCM_WIFI_BAND_2GHZ &&
              cs.width_mhz == 20u,
          "D11AC 20 MHz is 0x1000 -- THE VALUE THE OLD TABLE DID NOT HAVE, "
          "which would have made every ordinary channel decode with an "
          "unknown width");

    /* 5 GHz ch 36, 40 MHz: band 0xc000 | bw 0x1800. */
    CHECK(AppleBcmWifiDecodeChanspec(0xd824u, ac, &cs) == 1, "5G/40 decodes");
    CHECK(cs.band == APPLE_BCM_WIFI_BAND_5GHZ && cs.width_mhz == 40u,
          "D11AC 40 MHz is 0x1800, not 0x0c00");

    CHECK(AppleBcmWifiDecodeChanspec(0xe024u, ac, &cs) == 1 &&
              cs.width_mhz == 80u,
          "D11AC 80 MHz is 0x2000");
    CHECK(AppleBcmWifiDecodeChanspec(0xe824u, ac, &cs) == 1 &&
              cs.width_mhz == 160u,
          "D11AC 160 MHz is 0x2800");

    /* Band values are not ordinal: 5G (0xc000) is numerically ABOVE 6G
     * (0x4000), and 2G is zero. */
    CHECK(AppleBcmWifiDecodeChanspec(0x5025u, ac, &cs) == 1 &&
              cs.band == APPLE_BCM_WIFI_BAND_6GHZ,
          "D11AC 6 GHz is 0x4000, numerically BELOW 5 GHz");

    /*
     * THE TRAP THE FIRST VERSION FELL INTO, PINNED FROM THE OTHER SIDE:
     * 0x0800 is D11AC's 10 MHz, and the old table called it 20 MHz.
     */
    CHECK(AppleBcmWifiDecodeChanspec(0x0806u, ac, &cs) == 1 &&
              cs.width_mhz == 10u,
          "0x0800 under D11AC is 10 MHz -- the old table called this 20 MHz");

    /* BW_320 shares encoding 0x0000 with 'no bandwidth bits'; 80+80 has no
     * single contiguous width. Both are unknown, not guessed. */
    CHECK(AppleBcmWifiDecodeChanspec(0x0006u, ac, &cs) == 1 &&
              cs.width_mhz == 0u,
          "D11AC bw 0x0000 is ambiguous (BW_320 vs unset) -> unknown");
    CHECK(AppleBcmWifiDecodeChanspec(0x3006u, ac, &cs) == 1 &&
              cs.width_mhz == 0u,
          "D11AC 80+80 has no single width -> unknown");

    /* Refusals. */
    CHECK(AppleBcmWifiDecodeChanspec(0x1000u, ac, &cs) == 0,
          "channel 0 is refused -- it is what a truncated reply looks like");
    CHECK(AppleBcmWifiDecodeChanspec(0x9006u, ac, &cs) == 0,
          "D11AC band 0x8000 (4G) has no mapping here and is refused");
    CHECK(AppleBcmWifiDecodeChanspec(0x1006u, 0u, &cs) == 0,
          "an unread io type (0) is refused rather than defaulted -- the two "
          "encodings disagree about this exact bit pattern");
}

static void
TestChanspecDecodeD11n(void)
{
    struct apple_bcm_wifi_chanspec cs;
    const uint32_t n = APPLE_BCM_WIFI_D11N_IOTYPE;

    /* D11N: band mask 0x3000 with 2G = 0x2000 (NOT zero, unlike D11AC). */
    CHECK(AppleBcmWifiDecodeChanspec(0x2806u, n, &cs) == 1, "2G/20 decodes");
    CHECK(cs.band == APPLE_BCM_WIFI_BAND_2GHZ && cs.width_mhz == 20u,
          "D11N 2 GHz is 0x2000 and 20 MHz is 0x0800");
    CHECK(AppleBcmWifiDecodeChanspec(0x1c24u, n, &cs) == 1 &&
              cs.band == APPLE_BCM_WIFI_BAND_5GHZ && cs.width_mhz == 40u,
          "D11N 5 GHz is 0x1000 and 40 MHz is 0x0c00 -- BOTH different from "
          "D11AC");
    CHECK(AppleBcmWifiDecodeChanspec(0x2406u, n, &cs) == 1 &&
              cs.width_mhz == 10u,
          "D11N 10 MHz is 0x0400");
    CHECK(AppleBcmWifiDecodeChanspec(0x0006u, n, &cs) == 0,
          "D11N band 0x0000 is unassigned and is refused");

    /*
     * THE SAME BIT PATTERN, BOTH WAYS. This is the single assertion that
     * would have caught the original defect, and it is why IoType is an
     * input rather than a constant.
     */
    {
        struct apple_bcm_wifi_chanspec asN;
        struct apple_bcm_wifi_chanspec asAc;

        CHECK(AppleBcmWifiDecodeChanspec(0x2806u, n, &asN) == 1,
              "0x2806 decodes under D11N");
        CHECK(AppleBcmWifiDecodeChanspec(0x2806u, APPLE_BCM_WIFI_D11AC_IOTYPE,
                                         &asAc) == 1,
              "0x2806 also decodes under D11AC");
        CHECK(asN.width_mhz == 20u && asAc.width_mhz == 160u,
              "0x2806 is 20 MHz under D11N and 160 MHz under D11AC -- the "
              "encodings are not compatible and a decoder that guesses is "
              "confidently wrong");
    }
}

static void
TestChanspecListParse(void)
{
    struct apple_bcm_wifi_chanspec out[8];
    const uint32_t ac = APPLE_BCM_WIFI_D11AC_IOTYPE;
    uint8_t buf[32];
    size_t n;

    memset(buf, 0, sizeof(buf));
    /* count = 3: 2G ch1/20 (0x1001), 5G ch36/80 (0xe024), and channel 0. */
    buf[0] = 3;
    buf[4] = 0x01; buf[5] = 0x10;
    buf[6] = 0x24; buf[7] = 0xe0;
    buf[8] = 0x00; buf[9] = 0x10;
    n = AppleBcmWifiParseChanspecList(buf, 10u, ac, out, 8u);
    CHECK(n == 2u,
          "a malformed entry is dropped without aborting the list");
    CHECK(out[0].channel == 1u && out[0].width_mhz == 20u, "first decoded");
    CHECK(out[1].channel == 36u && out[1].width_mhz == 80u, "second decoded");

    /* THE FAIL-CLOSED CASES. Each returns 0, so a caller that publishes only
     * what this returns publishes nothing at all. */
    CHECK(AppleBcmWifiParseChanspecList(buf, 3u, ac, out, 8u) == 0,
          "a buffer too short to hold the count publishes nothing");
    CHECK(AppleBcmWifiParseChanspecList(buf, 10u, 0u, out, 8u) == 0,
          "an unread io type publishes nothing -- decoding under a guessed "
          "encoding is the failure this plumbing exists to avoid");
    memset(buf, 0, sizeof(buf));
    CHECK(AppleBcmWifiParseChanspecList(buf, 8u, ac, out, 8u) == 0,
          "a zero count publishes nothing");
    buf[0] = 100;
    CHECK(AppleBcmWifiParseChanspecList(buf, 10u, ac, out, 8u) == 0,
          "a count larger than the buffer is malformed and publishes nothing");
    CHECK(AppleBcmWifiParseChanspecList(NULL, 10u, ac, out, 8u) == 0,
          "a NULL reply publishes nothing");
    CHECK(AppleBcmWifiParseChanspecList(buf, 10u, ac, out, 0u) == 0,
          "a zero-capacity output publishes nothing");

    memset(buf, 0, sizeof(buf));
    buf[0] = 4;
    buf[4] = 0x01; buf[5] = 0x10;
    buf[6] = 0x02; buf[7] = 0x10;
    buf[8] = 0x03; buf[9] = 0x10;
    buf[10] = 0x04; buf[11] = 0x10;
    CHECK(AppleBcmWifiParseChanspecList(buf, 12u, ac, out, 2u) == 2u,
          "the parser stops at MaxOut");
}

/*
 * ==========================================================================
 * THE FIRMWARE EVENT MASK, AND THE ONE BIT THAT MUST STAY CLEAR.
 * ==========================================================================
 */
static void
TestEventMaskOp(void)
{
    struct apple_bcm_wifi_iovar_op op;
    const uint8_t *mask;
    size_t i;
    unsigned set = 0;

    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildEventMaskOp(&op) == 1, "the event mask builds");
    CHECK(op.command == APPLE_BCM_WIFI_C_SET_VAR, "it is a SET_VAR iovar");
    CHECK(memcmp(op.payload, "event_msgs", 11) == 0,
          "the iovar is event_msgs");
    CHECK(op.payload_length == 11u + APPLE_BCM_WIFI_EVENT_MASK_BYTES,
          "the payload is the name plus a 16-byte bit array");
    mask = op.payload + 11;

#define BITSET(code) ((mask[(code) / 8u] >> ((code) % 8u)) & 1u)
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_SET_SSID) == 1u, "SET_SSID(0) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_DEAUTH_IND) == 1u,
          "DEAUTH_IND(6) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_DISASSOC_IND) == 1u,
          "DISASSOC_IND(12) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_LINK) == 1u, "LINK(16) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_IF) == 1u,
          "IF(54) enabled, as brcmf_fweh_activate_events() always does");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_ESCAN_RESULT) == 1u,
          "ESCAN_RESULT(69) enabled");

    /*
     * THE LANDMINE. brcmf_is_nonetwork() treats any PSK_SUP event whose
     * status is not FWSUP_COMPLETED as a connection failure, with no
     * use_fwsup guard. This driver runs the HOST supplicant, so the event is
     * never enabled and the question cannot arise.
     */
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_PSK_SUP) == 0u,
          "PSK_SUP(46) is NOT enabled -- it is the firmware supplicant's "
          "event and this driver uses the host supplicant");

    /* Nothing else is enabled: an event with no handler costs a posted
     * buffer, a ring entry and a poll tick, and buys nothing. */
    for (i = 0; i < APPLE_BCM_WIFI_EVENT_MASK_BYTES * 8u; i++)
        if (BITSET(i))
            set++;
    CHECK(set == 6u, "exactly six events are enabled and no others");
#undef BITSET
}


int
main(void)
{
    TestOpenSequence();
    TestWpa2PskSequence();
    TestWpa3SaeSequence();
    TestRejectsOverlongInputs();
    TestDisconnectOp();
    TestEventParseLink();
    TestEventRejectsWrongOui();
    TestEventRejectsTruncated();
    TestEventRejectsOversizedDatalen();
    TestHostSupplicantConnectSequence();
    TestAddCipherKeyOp();
    TestExtendedJoinLayout();
    TestChanspecDecodeD11ac();
    TestChanspecDecodeD11n();
    TestChanspecListParse();
    TestEventMaskOp();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiProtocolTests: all tests passed\n");
    return 0;
}
