/* Copyright (c) 2026 Aurora Silicon */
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

static void
HexEncode(const uint8_t digest[32], char out[65])
{
    static const char hexDigits[] = "0123456789abcdef";
    int i;

    for (i = 0; i < 32; i++) {
        out[i * 2] = hexDigits[digest[i] >> 4];
        out[i * 2 + 1] = hexDigits[digest[i] & 0xfu];
    }
    out[64] = '\0';
}

/* FIPS 180-4 / well-known test vectors. */
static void
TestKnownVectors(void)
{
    struct apple_bcm_wifi_sha256_context ctx;
    uint8_t digest[32];
    char hex[65];

    AppleBcmWifiSha256Init(&ctx);
    AppleBcmWifiSha256Final(&ctx, digest);
    HexEncode(digest, hex);
    CHECK(strcmp(hex,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b78"
                "52b855") == 0,
          "sha256(\"\") matches the known digest");

    AppleBcmWifiSha256Init(&ctx);
    AppleBcmWifiSha256Update(&ctx, "abc", 3);
    AppleBcmWifiSha256Final(&ctx, digest);
    HexEncode(digest, hex);
    CHECK(strcmp(hex,
                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f2"
                "0015ad") == 0,
          "sha256(\"abc\") matches the known digest");

    AppleBcmWifiSha256Init(&ctx);
    AppleBcmWifiSha256Update(
        &ctx,
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56);
    AppleBcmWifiSha256Final(&ctx, digest);
    HexEncode(digest, hex);
    CHECK(strcmp(hex,
                "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419"
                "db06c1") == 0,
          "sha256(56-byte NIST vector) matches the known digest");

    {
        /* one million 'a' characters, fed in 1000-byte chunks to exercise
         * the internal 64-byte block buffering across many Update calls. */
        char block[1000];
        size_t i;

        memset(block, 'a', sizeof(block));
        AppleBcmWifiSha256Init(&ctx);
        for (i = 0; i < 1000; i++)
            AppleBcmWifiSha256Update(&ctx, block, sizeof(block));
        AppleBcmWifiSha256Final(&ctx, digest);
        HexEncode(digest, hex);
        CHECK(strcmp(hex,
                    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39"
                    "ccc7112cd0") == 0,
              "sha256(a*1000000) matches the known digest");
    }
}

static void
TestByteAtATimeMatchesBulk(void)
{
    struct apple_bcm_wifi_sha256_context bulkCtx;
    struct apple_bcm_wifi_sha256_context byteCtx;
    uint8_t bulkDigest[32];
    uint8_t byteDigest[32];
    static const char message[] =
        "The quick brown fox jumps over the lazy dog, and then some more "
        "bytes to cross a 64-byte block boundary more than once.";
    size_t i;

    AppleBcmWifiSha256Init(&bulkCtx);
    AppleBcmWifiSha256Update(&bulkCtx, message, sizeof(message) - 1);
    AppleBcmWifiSha256Final(&bulkCtx, bulkDigest);

    AppleBcmWifiSha256Init(&byteCtx);
    for (i = 0; i < sizeof(message) - 1; i++)
        AppleBcmWifiSha256Update(&byteCtx, message + i, 1);
    AppleBcmWifiSha256Final(&byteCtx, byteDigest);

    CHECK(memcmp(bulkDigest, byteDigest, 32) == 0,
          "one bulk update matches many single-byte updates");
}

static void
TestHexCompare(void)
{
    uint8_t digest[32];
    size_t i;

    for (i = 0; i < 32; i++)
        digest[i] = (uint8_t)i;

    CHECK(AppleBcmWifiSha256DigestMatchesHex(
              digest,
              "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c"
              "1d1e1f") == 1,
          "lowercase hex compare matches");
    CHECK(AppleBcmWifiSha256DigestMatchesHex(
              digest,
              "000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C"
              "1D1E1F") == 1,
          "uppercase hex compare matches");
    CHECK(AppleBcmWifiSha256DigestMatchesHex(
              digest,
              "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
              "ffffff") == 0,
          "wrong digest does not match");
    CHECK(AppleBcmWifiSha256DigestMatchesHex(digest, "00") == 0,
          "too-short hex string is rejected");
    CHECK(AppleBcmWifiSha256DigestMatchesHex(digest, NULL) == 0,
          "NULL hex string is rejected");
}

int
main(void)
{
    TestKnownVectors();
    TestByteAtATimeMatchesBulk();
    TestHexCompare();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiSha256Tests: all tests passed\n");
    return 0;
}
