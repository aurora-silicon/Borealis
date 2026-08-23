/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "../AppleAopBusCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-aop-bus: FAIL: %s\n", what);
        exit(1);
    }
}

static int announce(struct ntasi_aop_bus_registry *registry, const char *name,
                    uint8_t endpoint, uint32_t channel,
                    enum ntasi_aop_bus_announce_result *result, uint32_t *index)
{
    return ntasi_aop_bus_registry_announce(registry, name, strlen(name), endpoint,
                                           channel, result, index);
}

/* -- PDO identity -------------------------------------------------------- */

static void test_name_legality(void)
{
    /* The three names aop.rs:732-736 knows. */
    check(ntasi_aop_bus_name_is_legal("las", 3), "\"las\" is a legal name");
    check(ntasi_aop_bus_name_is_legal("als", 3), "\"als\" is a legal name");
    check(ntasi_aop_bus_name_is_legal("aop-audio", 9),
          "\"aop-audio\" is legal: the hyphen is allowed in a device ID");

    check(!ntasi_aop_bus_name_is_legal("", 0), "an empty name is refused");
    check(!ntasi_aop_bus_name_is_legal(NULL, 3), "a NULL name is refused");
    check(!ntasi_aop_bus_name_is_legal("aop audio", 9),
          "a space is refused: device IDs may not contain one");
    check(!ntasi_aop_bus_name_is_legal("a,b", 3), "a comma is refused");
    check(!ntasi_aop_bus_name_is_legal("a\\b", 3),
          "a backslash is refused: it separates enumerator from ID");
    check(!ntasi_aop_bus_name_is_legal("caf\xc3\xa9", 5), "non-ASCII is refused");
    check(!ntasi_aop_bus_name_is_legal("a\tb", 3), "a control character is refused");

    /* Exactly the 20-byte wire field, and one past it. */
    check(ntasi_aop_bus_name_is_legal("12345678901234567890", 20),
          "a name filling the 20-byte announce field is legal");
    check(!ntasi_aop_bus_name_is_legal("123456789012345678901", 21),
          "a name longer than the announce field cannot exist and is refused");
}

static void test_hardware_id(void)
{
    char buffer[NTASI_AOP_BUS_HWID_MAX + 4];
    size_t length = 0;

    memset(buffer, 0xcd, sizeof(buffer));
    check(ntasi_aop_bus_hardware_id("las", 3, buffer, sizeof(buffer), &length) ==
              NTASI_AOP_BUS_OK,
          "\"las\" produces a hardware ID");
    check(strcmp(buffer, "AOP\\SVC_LAS") == 0, "\"las\" -> AOP\\SVC_LAS");
    check(length == strlen("AOP\\SVC_LAS"), "the length excludes the NUL");

    check(ntasi_aop_bus_hardware_id("aop-audio", 9, buffer, sizeof(buffer), &length) ==
              NTASI_AOP_BUS_OK,
          "\"aop-audio\" produces a hardware ID");
    check(strcmp(buffer, "AOP\\SVC_AOP-AUDIO") == 0,
          "\"aop-audio\" -> AOP\\SVC_AOP-AUDIO, upper-cased with the hyphen kept");

    /*
     * Truncation is refused, never performed. A truncated hardware ID either
     * matches nothing or -- far worse -- matches a different service's.
     */
    check(ntasi_aop_bus_hardware_id("las", 3, buffer, strlen("AOP\\SVC_LAS"), &length) ==
              NTASI_AOP_BUS_ERR_CAPACITY,
          "a buffer with no room for the NUL is refused");
    check(ntasi_aop_bus_hardware_id("las", 3, NULL, sizeof(buffer), &length) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "a NULL buffer is refused");

    /* An illegal name is refused rather than sanitised. */
    check(ntasi_aop_bus_hardware_id("aop audio", 9, buffer, sizeof(buffer), &length) ==
              NTASI_AOP_BUS_ERR_MALFORMED,
          "a name with a space is refused, not sanitised into a colliding ID");

    /* The declared maximum really does hold the longest legal name. */
    check(ntasi_aop_bus_hardware_id("12345678901234567890", 20, buffer,
                                    NTASI_AOP_BUS_HWID_MAX, &length) ==
              NTASI_AOP_BUS_OK,
          "NTASI_AOP_BUS_HWID_MAX is large enough for the longest legal name");
}

/* -- the registry -------------------------------------------------------- */

static void test_registry_first_scan(void)
{
    struct ntasi_aop_bus_registry registry;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;
    uint32_t lost = 0;

    ntasi_aop_bus_registry_init(&registry);
    check(registry.count == 0 && registry.generation == 0 && !registry.scanning,
          "a fresh registry is empty and not scanning");

    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK,
          "the first scan begins");
    check(registry.generation == 1, "the generation advanced");

    check(announce(&registry, "aop-audio", 0x27, 0x1000, &result, &index) ==
              NTASI_AOP_BUS_OK,
          "the audio service announces");
    check(result == NTASI_AOP_BUS_ANNOUNCE_NEW, "it is new");
    check(index == 0, "it is the first service");

    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "the lid angle service announces");
    check(result == NTASI_AOP_BUS_ANNOUNCE_NEW && index == 1, "it is the second");

    check(announce(&registry, "als", 0x24, 0x3000, &result, &index) == NTASI_AOP_BUS_OK,
          "the ambient light service announces on the SAME endpoint");
    check(result == NTASI_AOP_BUS_ANNOUNCE_NEW && index == 2, "it is the third");

    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK,
          "the scan ends");
    check(lost == 0, "nothing was lost on the first scan");
    check(registry.count == 3, "three services are registered");
    check(registry.announcements_seen == 3 && registry.announcements_rejected == 0,
          "three announcements, none rejected");
}

static void test_registry_identity_is_the_name(void)
{
    struct ntasi_aop_bus_registry registry;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan");
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las announces");

    /* Same name, same address: nothing changes. */
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las announces again identically");
    check(result == NTASI_AOP_BUS_ANNOUNCE_UNCHANGED, "it is unchanged");
    check(registry.count == 1, "a repeat announcement does not create a second entry");

    /*
     * THE LOAD-BEARING CASE. Same name, different address. The PDO must
     * survive: if the address were part of identity, WDF would surprise-remove
     * the child and add a different one, unloading the driver and destroying
     * its VHF child for an internal firmware detail moving.
     */
    check(announce(&registry, "las", 0x25, 0x9999, &result, &index) == NTASI_AOP_BUS_OK,
          "las announces at a new endpoint and channel");
    check(result == NTASI_AOP_BUS_ANNOUNCE_READDRESSED, "it is a readdress");
    check(index == 0, "it is the SAME service index -- the PDO survives");
    check(registry.count == 1, "no second entry was created");
    check(registry.services[0].endpoint == 0x25 && registry.services[0].channel == 0x9999,
          "the address was updated in place");
    check(registry.services[0].readdress_count == 1, "the readdress was counted");
    check(registry.services[0].announce_count == 3, "all three announcements counted");
}

static void test_registry_rejections(void)
{
    struct ntasi_aop_bus_registry registry;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan");

    /* 0x1f is below the AFK window; 0x2f is past it. */
    check(announce(&registry, "las", 0x1f, 0x2000, &result, &index) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "an endpoint below 0x20 is refused");
    check(announce(&registry, "las", 0x2f, 0x2000, &result, &index) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "an endpoint past 0x2e is refused");
    check(announce(&registry, "las", 0x2e, 0x2000, &result, &index) ==
              NTASI_AOP_BUS_OK,
          "0x2e is the last legal AFK endpoint");

    check(announce(&registry, "bad name", 0x24, 0x1, &result, &index) ==
              NTASI_AOP_BUS_ERR_MALFORMED,
          "a name that cannot become a device ID is refused");
    check(announce(&registry, "", 0x24, 0x1, &result, &index) ==
              NTASI_AOP_BUS_ERR_MALFORMED,
          "an empty name is refused");

    check(registry.count == 1, "only the legal announcement was registered");
    check(registry.announcements_rejected == 4,
          "every rejection was counted, so a firmware announcing names this "
          "rule refuses is visible rather than invisible");
}

static void test_registry_capacity(void)
{
    struct ntasi_aop_bus_registry registry;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;
    char name[8];
    uint32_t i;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan");

    for (i = 0; i < NTASI_AOP_BUS_MAX_SERVICES; i++) {
        snprintf(name, sizeof(name), "svc%u", i);
        check(announce(&registry, name, 0x20, i, &result, &index) == NTASI_AOP_BUS_OK,
              "a service fits");
    }
    check(registry.count == NTASI_AOP_BUS_MAX_SERVICES, "the table is full");

    snprintf(name, sizeof(name), "svcX");
    check(announce(&registry, name, 0x20, 999, &result, &index) ==
              NTASI_AOP_BUS_ERR_CAPACITY,
          "a malformed or unexpected stream cannot grow the table without bound");

    /* A KNOWN name still works when the table is full -- it needs no new slot. */
    check(announce(&registry, "svc0", 0x21, 4242, &result, &index) == NTASI_AOP_BUS_OK,
          "a known service can still be readdressed when the table is full");
    check(result == NTASI_AOP_BUS_ANNOUNCE_READDRESSED, "and it is a readdress");
}

/*
 * A coprocessor restart. This is the case the identity/address split and the
 * generation counter exist for.
 */
static void test_registry_coprocessor_restart(void)
{
    struct ntasi_aop_bus_registry registry;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;
    uint32_t lost = 0;

    ntasi_aop_bus_registry_init(&registry);

    /* Boot 1: three services. */
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan 1");
    check(announce(&registry, "aop-audio", 0x27, 0x1000, &result, &index) ==
              NTASI_AOP_BUS_OK, "audio");
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las");
    check(announce(&registry, "als", 0x24, 0x3000, &result, &index) == NTASI_AOP_BUS_OK,
          "als");
    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end 1");
    check(lost == 0, "nothing lost");

    /*
     * Boot 2: the coprocessor restarted. Audio came back at a different
     * channel, las came back unchanged, als did not come back at all.
     */
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan 2");
    check(announce(&registry, "aop-audio", 0x27, 0x7777, &result, &index) ==
              NTASI_AOP_BUS_OK, "audio re-announces");
    check(result == NTASI_AOP_BUS_ANNOUNCE_READDRESSED,
          "audio is readdressed, not recreated: its ACX circuit survives");
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las re-announces identically");
    check(result == NTASI_AOP_BUS_ANNOUNCE_UNCHANGED, "las is unchanged");

    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end 2");
    check(lost == 1, "exactly one service was lost");
    check(registry.count == 3, "the entry is retained, not deleted");
    check(!registry.services[2].present, "als is marked not present");
    check(registry.services[2].ever_present,
          "als's sticky ever_present survives, so telemetry still records that "
          "this machine once announced it");
    check(registry.services[0].present && registry.services[1].present,
          "the other two are still present");

    /* Boot 3: als comes back. It must REVIVE the same entry, not create a new one. */
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan 3");
    check(announce(&registry, "als", 0x24, 0x3000, &result, &index) == NTASI_AOP_BUS_OK,
          "als comes back");
    check(result == NTASI_AOP_BUS_ANNOUNCE_REVIVED, "it is a revival");
    check(index == 2, "it reused its original index");
    check(registry.count == 3, "no fourth entry was created");
    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end 3");
    check(lost == 2, "audio and las were not re-announced in scan 3, so both lost");
}

static void test_registry_scan_discipline(void)
{
    struct ntasi_aop_bus_registry registry;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_end_scan(&registry, NULL) == NTASI_AOP_BUS_ERR_STATE,
          "ending a scan that never began is refused");
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "begin");
    /*
     * Refused rather than counted: a second BeginScan without an EndScan means
     * the caller lost track of a restart, and continuing would leave the PDOs
     * of departed services present forever.
     */
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_ERR_STATE,
          "a nested scan is refused");
    check(ntasi_aop_bus_registry_end_scan(&registry, NULL) == NTASI_AOP_BUS_OK, "end");
}

static void test_registry_lookup(void)
{
    struct ntasi_aop_bus_registry registry;
    enum ntasi_aop_bus_announce_result result;
    const struct ntasi_aop_bus_service *service;
    uint32_t index = 0;
    uint32_t lost = 0;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan");
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las");
    check(announce(&registry, "als", 0x24, 0x3000, &result, &index) == NTASI_AOP_BUS_OK,
          "als on the same endpoint, different channel");
    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end");

    service = ntasi_aop_bus_registry_find_by_name(&registry, "las", 3);
    check(service != NULL && service->channel == 0x2000, "lookup by name finds las");
    check(ntasi_aop_bus_registry_find_by_name(&registry, "nope", 4) == NULL,
          "an unknown name is not found");

    /*
     * BOTH endpoint and channel must match. las and als share endpoint 0x24
     * here, which is exactly the arrangement m1n1's contradictory endpoint
     * tables suggest is possible -- a channel-only match would deliver the
     * light sensor's samples to the hinge sensor.
     */
    service = ntasi_aop_bus_registry_find_by_address(&registry, 0x24, 0x3000);
    check(service != NULL && strcmp(service->name, "als") == 0,
          "lookup by address distinguishes two services on one endpoint");
    check(ntasi_aop_bus_registry_find_by_address(&registry, 0x25, 0x2000) == NULL,
          "the right channel on the wrong endpoint does not match");
    check(ntasi_aop_bus_registry_find_by_address(&registry, 0x24, 0x4000) == NULL,
          "the right endpoint with an unknown channel does not match");
}

/* -- routing ------------------------------------------------------------- */

static void test_routing(void)
{
    struct ntasi_aop_bus_registry registry;
    struct ntasi_aop_bus_decision decision;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;
    uint32_t lost = 0;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan");
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las");
    check(announce(&registry, "aop-audio", 0x27, 0x1000, &result, &index) ==
              NTASI_AOP_BUS_OK, "audio");
    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end");

    /* An announcement is routed to the registry regardless of address. */
    check(ntasi_aop_bus_route(&registry, 0x26, 0x555,
                              NTASI_AOP_BUS_CATEGORY_REPORT,
                              NTASI_AOP_BUS_SUBTYPE_STD_SERVICE, 0,
                              &decision) == NTASI_AOP_BUS_OK,
          "an announcement routes");
    check(decision.action == NTASI_AOP_BUS_ACT_ANNOUNCE, "it is ACT_ANNOUNCE");

    /* A sample goes to the service that owns its (endpoint, channel). */
    check(ntasi_aop_bus_route(&registry, 0x24, 0x2000, NTASI_AOP_BUS_CATEGORY_REPORT,
                              NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT, 0,
                              &decision) == NTASI_AOP_BUS_OK,
          "a fakehid report routes");
    check(decision.action == NTASI_AOP_BUS_ACT_REPORT, "it is ACT_REPORT");
    check(decision.service_index == 0, "it went to las, not to audio");

    /*
     * THE REGRESSION THIS WHOLE FILE EXISTS TO PREVENT. Under the current
     * AppleAopHw.c, an audio configuration call in flight drains the ring and
     * `continue`s past this entry (AppleAopHw.c:801-830), destroying it. Here
     * it is routed, and it is routed to the RIGHT child.
     */
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPORT,
                              NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT, 0,
                              &decision) == NTASI_AOP_BUS_OK,
          "a report on the audio address routes");
    check(decision.action == NTASI_AOP_BUS_ACT_REPORT && decision.service_index == 1,
          "it went to audio, not to las");

    /* A sample for an address nobody claimed is named, not silently dropped. */
    check(ntasi_aop_bus_route(&registry, 0x28, 0x7777, NTASI_AOP_BUS_CATEGORY_REPORT,
                              NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT, 0,
                              &decision) == NTASI_AOP_BUS_OK,
          "an unclaimed report routes");
    check(decision.action == NTASI_AOP_BUS_ACT_UNCLAIMED,
          "it is ACT_UNCLAIMED so it can be counted rather than vanishing");

    /* Every reply subtype completes a tag. */
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              NTASI_AOP_BUS_SUBTYPE_RETCODE, 3,
                              &decision) == NTASI_AOP_BUS_OK,
          "a RETCODE reply routes");
    check(decision.action == NTASI_AOP_BUS_ACT_COMPLETE && decision.tag == 3,
          "it completes tag 3");
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              NTASI_AOP_BUS_SUBTYPE_RETCODE_PAYLOAD, 1,
                              &decision) == NTASI_AOP_BUS_OK &&
              decision.action == NTASI_AOP_BUS_ACT_COMPLETE,
          "a RETCODE_PAYLOAD reply completes");
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              NTASI_AOP_BUS_SUBTYPE_STRING, 8,
                              &decision) == NTASI_AOP_BUS_OK &&
              decision.action == NTASI_AOP_BUS_ACT_COMPLETE,
          "a STRING reply completes");

    /*
     * tag = index + 1. aop.rs:438 tests `tag - 1 > len`, admitting tag == len+1
     * and indexing one past the array. This uses the inclusive bound.
     */
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              NTASI_AOP_BUS_SUBTYPE_RETCODE, 0,
                              &decision) == NTASI_AOP_BUS_ERR_MALFORMED,
          "tag 0 means \"none\" and is refused");
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              NTASI_AOP_BUS_SUBTYPE_RETCODE,
                              NTASI_AOP_BUS_MAX_CALLS, &decision) == NTASI_AOP_BUS_OK,
          "the last legal tag is accepted");
    check(ntasi_aop_bus_route(&registry, 0x27, 0x1000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              NTASI_AOP_BUS_SUBTYPE_RETCODE,
                              NTASI_AOP_BUS_MAX_CALLS + 1u,
                              &decision) == NTASI_AOP_BUS_ERR_MALFORMED,
          "one past the table is refused rather than indexed");

    /*
     * Firmware is allowed to say things this driver does not understand. That
     * is ACT_UNKNOWN, not an error: failing the drain on an unrecognised
     * subtype would wedge the ring over a message we simply do not need.
     */
    check(ntasi_aop_bus_route(&registry, 0x24, 0x2000, NTASI_AOP_BUS_CATEGORY_REPORT,
                              0x99, 0, &decision) == NTASI_AOP_BUS_OK &&
              decision.action == NTASI_AOP_BUS_ACT_UNKNOWN,
          "an unknown REPORT subtype is ACT_UNKNOWN, not a drain failure");
    check(ntasi_aop_bus_route(&registry, 0x24, 0x2000, NTASI_AOP_BUS_CATEGORY_NOTIFY,
                              NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT, 0,
                              &decision) == NTASI_AOP_BUS_OK &&
              decision.action == NTASI_AOP_BUS_ACT_UNKNOWN,
          "NOTIFY is outbound-only; an inbound one is ACT_UNKNOWN");
    check(ntasi_aop_bus_route(&registry, 0x24, 0x2000, NTASI_AOP_BUS_CATEGORY_REPLY,
                              0x99, 1, &decision) == NTASI_AOP_BUS_OK &&
              decision.action == NTASI_AOP_BUS_ACT_UNKNOWN,
          "an unknown REPLY subtype is ACT_UNKNOWN");

    check(ntasi_aop_bus_route(NULL, 0x24, 0, 0, 0, 0, &decision) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "a NULL registry is refused");
    check(ntasi_aop_bus_route(&registry, 0x24, 0, 0, 0, 0, NULL) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "a NULL decision is refused");
}

/* A report for a service that has gone missing must not be delivered. */
static void test_routing_ignores_missing_services(void)
{
    struct ntasi_aop_bus_registry registry;
    struct ntasi_aop_bus_decision decision;
    enum ntasi_aop_bus_announce_result result;
    uint32_t index = 0;
    uint32_t lost = 0;

    ntasi_aop_bus_registry_init(&registry);
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan 1");
    check(announce(&registry, "las", 0x24, 0x2000, &result, &index) == NTASI_AOP_BUS_OK,
          "las");
    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end 1");

    check(ntasi_aop_bus_route(&registry, 0x24, 0x2000, NTASI_AOP_BUS_CATEGORY_REPORT,
                              NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT, 0,
                              &decision) == NTASI_AOP_BUS_OK &&
              decision.action == NTASI_AOP_BUS_ACT_REPORT,
          "while present, its reports are delivered");

    /* A scan in which las does not re-announce. */
    check(ntasi_aop_bus_registry_begin_scan(&registry) == NTASI_AOP_BUS_OK, "scan 2");
    check(ntasi_aop_bus_registry_end_scan(&registry, &lost) == NTASI_AOP_BUS_OK, "end 2");
    check(lost == 1, "las was lost");

    check(ntasi_aop_bus_route(&registry, 0x24, 0x2000, NTASI_AOP_BUS_CATEGORY_REPORT,
                              NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT, 0,
                              &decision) == NTASI_AOP_BUS_OK,
          "a late report for a departed service still routes");
    check(decision.action == NTASI_AOP_BUS_ACT_UNCLAIMED,
          "but as UNCLAIMED, so it is not delivered to a child being removed");
}

/* -- tag ownership ------------------------------------------------------- */

static void test_call_ownership(void)
{
    struct ntasi_aop_bus_call_owners owners;

    ntasi_aop_bus_call_owners_init(&owners);

    check(ntasi_aop_bus_call_claim(&owners, 1, 0, 1) == NTASI_AOP_BUS_OK,
          "service 0 claims tag 1");
    check(ntasi_aop_bus_call_claim(&owners, 2, 1, 1) == NTASI_AOP_BUS_OK,
          "service 1 claims tag 2");

    check(ntasi_aop_bus_call_claim(&owners, 1, 1, 1) == NTASI_AOP_BUS_ERR_STATE,
          "a tag already in flight cannot be claimed twice");

    /*
     * THE SILENT BUG THIS PREVENTS. aop.rs completes whatever call the tag
     * indexes without asking who owns it, so a firmware that echoed a stale tag
     * would complete another child's call with someone else's retcode.
     */
    check(ntasi_aop_bus_call_verify(&owners, 1, 0) == NTASI_AOP_BUS_OK,
          "service 0 may complete tag 1");
    check(ntasi_aop_bus_call_verify(&owners, 1, 1) == NTASI_AOP_BUS_ERR_MISMATCH,
          "service 1 may NOT complete service 0's tag");
    check(ntasi_aop_bus_call_verify(&owners, 3, 0) == NTASI_AOP_BUS_ERR_NOT_FOUND,
          "a tag not in flight is NOT_FOUND: a late reply for an abandoned call");

    check(ntasi_aop_bus_call_claim(&owners, 0, 0, 1) == NTASI_AOP_BUS_ERR_ARGUMENT,
          "tag 0 means \"none\" and cannot be claimed");
    check(ntasi_aop_bus_call_claim(&owners, NTASI_AOP_BUS_MAX_CALLS + 1u, 0, 1) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "a tag past the table cannot be claimed");
    check(ntasi_aop_bus_call_claim(&owners, 3, NTASI_AOP_BUS_MAX_SERVICES, 1) ==
              NTASI_AOP_BUS_ERR_ARGUMENT,
          "a service index past the registry cannot claim");

    check(ntasi_aop_bus_call_release(&owners, 1) == NTASI_AOP_BUS_OK, "tag 1 releases");
    check(ntasi_aop_bus_call_release(&owners, 1) == NTASI_AOP_BUS_ERR_NOT_FOUND,
          "releasing twice is NOT_FOUND");
    check(ntasi_aop_bus_call_claim(&owners, 1, 5, 1) == NTASI_AOP_BUS_OK,
          "a released tag can be reclaimed by a different service");
}

static void test_call_bulk_release(void)
{
    struct ntasi_aop_bus_call_owners owners;

    ntasi_aop_bus_call_owners_init(&owners);
    check(ntasi_aop_bus_call_claim(&owners, 1, 0, 1) == NTASI_AOP_BUS_OK, "0 takes 1");
    check(ntasi_aop_bus_call_claim(&owners, 2, 0, 1) == NTASI_AOP_BUS_OK, "0 takes 2");
    check(ntasi_aop_bus_call_claim(&owners, 3, 1, 1) == NTASI_AOP_BUS_OK, "1 takes 3");

    /* A child is removed: only its calls are abandoned. */
    check(ntasi_aop_bus_call_release_service(&owners, 0) == 2,
          "removing service 0 abandons exactly its two calls");
    check(ntasi_aop_bus_call_verify(&owners, 3, 1) == NTASI_AOP_BUS_OK,
          "service 1's call is untouched");
    check(ntasi_aop_bus_call_release_service(&owners, 7) == 0,
          "removing a service with no calls abandons nothing");

    /*
     * D0Exit or a coprocessor crash: everything is abandoned, so a child
     * blocked on a call does not wait for a coprocessor that is gone.
     */
    check(ntasi_aop_bus_call_claim(&owners, 1, 0, 2) == NTASI_AOP_BUS_OK, "reclaim");
    check(ntasi_aop_bus_call_release_all(&owners) == 2, "both outstanding are released");
    check(ntasi_aop_bus_call_release_all(&owners) == 0, "a second sweep releases none");
}

int main(void)
{
    test_name_legality();
    test_hardware_id();
    test_registry_first_scan();
    test_registry_identity_is_the_name();
    test_registry_rejections();
    test_registry_capacity();
    test_registry_coprocessor_restart();
    test_registry_scan_discipline();
    test_registry_lookup();
    test_routing();
    test_routing_ignores_missing_services();
    test_call_ownership();
    test_call_bulk_release();
    printf("apple-aop-bus: service registry, routing and tag ownership passed\n");
    return 0;
}
