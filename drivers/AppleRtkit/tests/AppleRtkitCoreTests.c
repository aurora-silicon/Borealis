/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleRtkitCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-rtkit: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_type_field(void)
{
    check(NTASI_RTKIT_MGMT_TYPE_MASK == 0x0FF0000000000000ull, "MGMT_TYPE mask");
    check(ntasi_rtkit_with_mgmt_type(0, NTASI_RTKIT_MGMT_HELLO) == 0x0010000000000000ull,
          "with_type HELLO");
    check(ntasi_rtkit_mgmt_type(0x0010000000000000ull) == NTASI_RTKIT_MGMT_HELLO, "type HELLO");
    check(ntasi_rtkit_mgmt_type(ntasi_rtkit_with_mgmt_type(0, NTASI_RTKIT_MGMT_EPMAP)) ==
              NTASI_RTKIT_MGMT_EPMAP,
          "type EPMAP round-trip");
    /* Setting the type preserves unrelated payload bits. */
    uint64_t m = ntasi_rtkit_with_mgmt_type(0x0000000000ABCDEFull, NTASI_RTKIT_MGMT_EPMAP);
    check((m & 0xffffffffull) == 0xABCDEFull, "payload preserved");
    check(ntasi_rtkit_mgmt_type(m) == NTASI_RTKIT_MGMT_EPMAP, "type set over payload");
}

static void test_hello(void)
{
    uint16_t mn = 0, mx = 0, want = 0;

    uint64_t hello =
        ntasi_rtkit_with_mgmt_type(0, NTASI_RTKIT_MGMT_HELLO) | 11u | ((uint64_t)12u << 16);
    check(ntasi_rtkit_mgmt_type(hello) == NTASI_RTKIT_MGMT_HELLO, "hello is HELLO");
    ntasi_rtkit_hello_parse(hello, &mn, &mx);
    check(mn == 11 && mx == 12, "hello parse [11,12]");

    /* Negotiation matches m1n1: want = min(MAX=12, peer_max); overlap check. */
    check(ntasi_rtkit_hello_negotiate(11, 12, &want) && want == 12, "negotiate [11,12] -> 12");
    check(ntasi_rtkit_hello_negotiate(12, 14, &want) && want == 12, "negotiate [12,14] -> 12");
    check(ntasi_rtkit_hello_negotiate(10, 11, &want) && want == 11, "negotiate [10,11] -> 11");
    /* Non-overlapping windows fail. */
    check(!ntasi_rtkit_hello_negotiate(13, 14, &want), "negotiate [13,14] no overlap");
    check(!ntasi_rtkit_hello_negotiate(9, 10, &want), "negotiate [9,10] no overlap");
    check(!ntasi_rtkit_hello_negotiate(12, 11, &want),
          "negotiate inverted [12,11] range fails closed");

    /* HELLO_ACK carries the chosen version in both min and max. */
    uint64_t ack = ntasi_rtkit_hello_ack(12);
    check(ntasi_rtkit_mgmt_type(ack) == NTASI_RTKIT_MGMT_HELLO_ACK, "ack is HELLO_ACK");
    ntasi_rtkit_hello_parse(ack, &mn, &mx);
    check(mn == 12 && mx == 12, "ack version 12/12");
}

static void test_epmap(void)
{
    uint8_t base = 0xff;
    uint32_t bitmap = 0;
    bool last = false;

    /* base 0, endpoints crashlog/syslog/debug/ioreport (bits 1..4), last. */
    uint64_t msg = ntasi_rtkit_with_mgmt_type(0, NTASI_RTKIT_MGMT_EPMAP) | 0x1Eu |
                   NTASI_RTKIT_EPMAP_DONE;
    ntasi_rtkit_epmap_parse(msg, &base, &bitmap, &last);
    check(base == 0, "epmap base 0");
    check(bitmap == 0x1E, "epmap bitmap 0x1E");
    check(last, "epmap done");
    check(ntasi_rtkit_epmap_endpoint(base, 1) == NTASI_RTKIT_EP_CRASHLOG, "ep bit1=crashlog");
    check(ntasi_rtkit_epmap_endpoint(base, 2) == NTASI_RTKIT_EP_SYSLOG, "ep bit2=syslog");
    check(ntasi_rtkit_epmap_endpoint(base, 3) == NTASI_RTKIT_EP_DEBUG, "ep bit3=debug");
    check(ntasi_rtkit_epmap_endpoint(base, 4) == NTASI_RTKIT_EP_IOREPORT, "ep bit4=ioreport");

    /* base 1 shifts the endpoint index by 32 (m1n1: 32*base + bit). */
    uint64_t msg2 = ntasi_rtkit_with_mgmt_type(0, NTASI_RTKIT_MGMT_EPMAP) |
                    ((uint64_t)1 << NTASI_RTKIT_EPMAP_BASE_SHIFT) | 0x1u;
    ntasi_rtkit_epmap_parse(msg2, &base, &bitmap, &last);
    check(base == 1, "epmap base 1");
    check(!last, "epmap not done (no DONE bit)");
    check(ntasi_rtkit_epmap_endpoint(base, 0) == 32, "ep base1 bit0 = 32");
    check(ntasi_rtkit_epmap_endpoint(base, 5) == 37, "ep base1 bit5 = 37");
}

static void test_ep_valid(void)
{
    check(ntasi_rtkit_ep_valid(0), "ep 0 valid");
    check(ntasi_rtkit_ep_valid(NTASI_RTKIT_EP_OSLOG), "ep 8 valid");
    check(ntasi_rtkit_ep_valid(0xff), "ep 0xff valid");
    check(!ntasi_rtkit_ep_valid(0x100), "ep 0x100 invalid");
    check(!ntasi_rtkit_ep_valid(0x200), "ep 0x200 invalid");
}

int main(void)
{
    test_type_field();
    test_hello();
    test_epmap();
    test_ep_valid();
    printf("apple-rtkit: mailbox management codec passed\n");
    return 0;
}
