/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_AOP_BUS_CORE_H
#define NTASI_APPLE_AOP_BUS_CORE_H

/*
 * AppleAopBus portable core: the EPIC service registry, the inbound routing
 * decision, tag ownership, and PDO hardware-ID generation.
 *
 * See README.md for the full design.  The three things this file exists to
 * make true, none of which is true today:
 *
 *  1. EXACTLY ONE COMPONENT DRAINS A RING, AND IT ROUTES RATHER THAN FILTERS.
 *     ../AppleAopAudio/AppleAopHw.c has two sites that drain an RX ring and
 *     discard whatever they are not personally waiting for -- AppleAopEpicCall
 *     at :801-830 and AppleAopFindAudioService at :863-895.  Draining advances
 *     rptr, so a discarded entry is gone.  Today that is harmless because only
 *     one driver can be installed; the moment two are, each destroys the
 *     other's traffic.  ntasi_aop_bus_route() is the replacement: it returns a
 *     decision for every entry and never silently drops one.
 *
 *  2. SERVICE IDENTITY IS THE NAME; (ENDPOINT, CHANNEL) IS ONLY AN ADDRESS.
 *     WDF's child list splits these, and the split matters: if the address were
 *     part of identity, a coprocessor restart that moved a channel would
 *     surprise-remove the PDO and add a different one, unloading the child
 *     driver and destroying its VHF child or ACX circuit for an internal
 *     firmware detail.  With the name as identity the PDO survives and the
 *     address is refreshed in place.
 *
 *  3. A REPLY CANNOT COMPLETE ANOTHER CHILD'S CALL.  The 8-slot tag table is a
 *     bus-wide resource shared by every child.  aop.rs does not check tag
 *     ownership; here it is nearly free, and the bug it prevents is silent.
 *
 * No MMIO, no WDK dependency, no allocation.  Everything here is host-tested.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- status -------------------------------------------------------------- */

enum ntasi_aop_bus_status {
    NTASI_AOP_BUS_OK = 0,
    NTASI_AOP_BUS_ERR_ARGUMENT = -1,
    NTASI_AOP_BUS_ERR_CAPACITY = -2,
    NTASI_AOP_BUS_ERR_MALFORMED = -3,
    NTASI_AOP_BUS_ERR_MISMATCH = -4,
    NTASI_AOP_BUS_ERR_NOT_FOUND = -5,
    NTASI_AOP_BUS_ERR_STATE = -6,
};

/*
 * EPICServiceAnnounce.name is a fixed 20-byte field (aop.rs:105-113); aop.rs
 * derives the real length from the first NUL inside it.
 */
#define NTASI_AOP_BUS_NAME_MAX 20u

/*
 * The AFK endpoint window, aop.rs AFK_ENDPOINT_START / AFK_ENDPOINT_COUNT.
 * Repeated here rather than included so this core links standalone in tests.
 */
#define NTASI_AOP_BUS_EP_FIRST 0x20u
#define NTASI_AOP_BUS_EP_COUNT 0x0fu

/*
 * How many distinct services the bus will track.  The four names anyone has
 * ever seen are aop-audio, las, als and the unnamed remainder; 16 leaves room
 * for a firmware that announces more without letting a malformed stream grow
 * the table without bound.
 */
#define NTASI_AOP_BUS_MAX_SERVICES 16u

/* aop.rs AOP_MAX_CALLS; tag = index + 1 so that tag 0 can mean "none". */
#define NTASI_AOP_BUS_MAX_CALLS 8u

/* -- EPIC constants used by the router ----------------------------------- */

#define NTASI_AOP_BUS_CATEGORY_REPORT 0x00u
#define NTASI_AOP_BUS_CATEGORY_NOTIFY 0x10u
#define NTASI_AOP_BUS_CATEGORY_REPLY  0x20u

#define NTASI_AOP_BUS_SUBTYPE_STD_SERVICE     0xc0u
#define NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT  0xc4u
#define NTASI_AOP_BUS_SUBTYPE_RETCODE         0x84u
#define NTASI_AOP_BUS_SUBTYPE_RETCODE_PAYLOAD 0xa0u
#define NTASI_AOP_BUS_SUBTYPE_STRING          0x8au

/* -- the service registry ------------------------------------------------ */

struct ntasi_aop_bus_service {
    char     name[NTASI_AOP_BUS_NAME_MAX + 1]; /* NUL terminated */
    uint8_t  name_length;

    uint8_t  endpoint; /* address, not identity */
    uint32_t channel;  /* address, not identity */

    bool     present;      /* seen in the current scan generation */
    bool     ever_present; /* sticky: seen at least once, ever      */
    uint32_t generation;   /* the scan in which it was last seen    */

    /* Observations, for telemetry.  Never used to make a decision. */
    uint32_t announce_count;
    uint32_t readdress_count;
    uint64_t reports_routed;
    uint64_t reports_dropped_unclaimed;
};

struct ntasi_aop_bus_registry {
    struct ntasi_aop_bus_service services[NTASI_AOP_BUS_MAX_SERVICES];
    uint32_t count;
    uint32_t generation;
    bool     scanning;

    /* Observations. */
    uint32_t announcements_seen;
    uint32_t announcements_rejected;
    uint32_t services_lost;
};

void ntasi_aop_bus_registry_init(struct ntasi_aop_bus_registry *registry);

/*
 * Bracket a bring-up (or a re-bring-up after a coprocessor restart).  Between
 * BeginScan and EndScan, every announcement marks its service present in the
 * new generation; EndScan then reports which services were NOT re-announced so
 * the caller can mark those PDOs missing.
 *
 * Nesting is refused rather than counted: a second BeginScan without an
 * EndScan means the caller lost track of a restart, and continuing would
 * silently retain services that are gone.
 */
int ntasi_aop_bus_registry_begin_scan(struct ntasi_aop_bus_registry *registry);

/* What an announcement did to the registry. */
enum ntasi_aop_bus_announce_result {
    NTASI_AOP_BUS_ANNOUNCE_NEW = 0,        /* first time ever: create a PDO   */
    NTASI_AOP_BUS_ANNOUNCE_UNCHANGED = 1,  /* same name, same address         */
    NTASI_AOP_BUS_ANNOUNCE_READDRESSED = 2,/* same name, new endpoint/channel */
    NTASI_AOP_BUS_ANNOUNCE_REVIVED = 3,    /* known name, was missing         */
};

/*
 * Record an announcement.  `name` is the raw announced bytes and `name_length`
 * the length aop.rs would derive from the first NUL in the 20-byte field.
 *
 * IDENTITY IS THE NAME.  A second announcement of a known name never creates a
 * second service; it updates the address in place and says READDRESSED, which
 * is what lets a PDO survive a coprocessor restart.
 *
 * Rejects (and counts in announcements_rejected):
 *   - an empty name, or one longer than the 20-byte wire field;
 *   - an endpoint outside 0x20..0x2e, which cannot be an AFK endpoint;
 *   - a name that is not a legal device-ID component (see
 *     ntasi_aop_bus_name_is_legal) -- such a service cannot be given a PDO, and
 *     mangling it would risk binding the wrong driver;
 *   - a new name when the table is full.
 */
int ntasi_aop_bus_registry_announce(struct ntasi_aop_bus_registry *registry,
                                    const char *name, size_t name_length,
                                    uint8_t endpoint, uint32_t channel,
                                    enum ntasi_aop_bus_announce_result *out_result,
                                    uint32_t *out_index);

/*
 * Close the scan.  Any service not seen in this generation has `present`
 * cleared; the caller should mark those PDOs missing.  Services keep their
 * identity and their sticky `ever_present`, so a service that comes back later
 * REVIVES the same entry rather than creating a new one.
 */
int ntasi_aop_bus_registry_end_scan(struct ntasi_aop_bus_registry *registry,
                                    uint32_t *out_lost);

/* Lookups.  Both return NULL rather than an error for "no such service". */
const struct ntasi_aop_bus_service *
ntasi_aop_bus_registry_find_by_name(const struct ntasi_aop_bus_registry *registry,
                                    const char *name, size_t name_length);

/*
 * The listener key, exactly as aop.rs:746-752 uses it: a fakehid report belongs
 * to the service whose endpoint AND channel both match.  Matching on channel
 * alone is wrong -- channels are only unique within an endpoint.
 */
const struct ntasi_aop_bus_service *
ntasi_aop_bus_registry_find_by_address(const struct ntasi_aop_bus_registry *registry,
                                       uint8_t endpoint, uint32_t channel);

/* -- inbound routing ----------------------------------------------------- */

/*
 * What the drain should do with one entry.  There is no "drop it silently"
 * outcome: every entry produces a decision, and the ones the bus cannot act on
 * are named so they can be counted.
 */
enum ntasi_aop_bus_action {
    NTASI_AOP_BUS_ACT_ANNOUNCE = 0,   /* REPORT/STD_SERVICE: parse + register */
    NTASI_AOP_BUS_ACT_REPORT = 1,     /* REPORT/FAKEHID: deliver to a child   */
    NTASI_AOP_BUS_ACT_COMPLETE = 2,   /* REPLY (any): complete an in-flight tag */
    NTASI_AOP_BUS_ACT_UNCLAIMED = 3,  /* a report for a service with no child */
    NTASI_AOP_BUS_ACT_UNKNOWN = 4,    /* a category/subtype pair we do not know*/
};

struct ntasi_aop_bus_decision {
    enum ntasi_aop_bus_action action;
    uint32_t service_index; /* valid for REPORT/UNCLAIMED */
    uint16_t tag;           /* valid for COMPLETE         */
};

/*
 * Route one decoded EPIC header.  `endpoint` is the AFK endpoint the entry came
 * off; `channel` is the QUEUE-ENTRY channel, which is what aop.rs:413 passes to
 * process_fakehid_report -- note that this is a different field from the
 * channel inside a service ANNOUNCE body (aop.rs:401), and conflating them
 * binds a listener that never fires.
 *
 * Returns ERR_MALFORMED for a REPLY whose tag is out of range.  An unrecognised
 * category/subtype is ACT_UNKNOWN and NOT an error: firmware is allowed to say
 * things this driver does not understand, and the honest response is to count
 * them rather than to fail the drain.
 */
int ntasi_aop_bus_route(const struct ntasi_aop_bus_registry *registry,
                        uint8_t endpoint, uint32_t channel, uint8_t category,
                        uint16_t subtype, uint16_t tag,
                        struct ntasi_aop_bus_decision *out);

/* -- tag ownership ------------------------------------------------------- */

/*
 * The 8-slot in-flight call table is bus-wide: every child's EPIC calls share
 * it.  ../AppleAopAudio/AppleAopAfkCore.h already models allocation and
 * completion and is host-tested; what it does NOT model is which child owns a
 * tag, so a reply could complete a different child's call.  aop.rs has the same
 * gap.  This table adds only the ownership question.
 */
struct ntasi_aop_bus_call_owner {
    bool     in_use;
    uint32_t service_index;
    uint32_t generation; /* the scan generation the call was issued in */
};

struct ntasi_aop_bus_call_owners {
    struct ntasi_aop_bus_call_owner slots[NTASI_AOP_BUS_MAX_CALLS];
};

void ntasi_aop_bus_call_owners_init(struct ntasi_aop_bus_call_owners *owners);

/* Record that `tag` belongs to `service_index`. Rejects a busy or bad tag. */
int ntasi_aop_bus_call_claim(struct ntasi_aop_bus_call_owners *owners, uint16_t tag,
                             uint32_t service_index, uint32_t generation);

/*
 * Check a reply's tag against its claimed owner.  Returns ERR_MISMATCH when the
 * tag is in flight for a DIFFERENT service, ERR_NOT_FOUND when it is not in
 * flight at all (a late reply for a call already abandoned), and OK otherwise.
 */
int ntasi_aop_bus_call_verify(const struct ntasi_aop_bus_call_owners *owners,
                              uint16_t tag, uint32_t service_index);

int ntasi_aop_bus_call_release(struct ntasi_aop_bus_call_owners *owners, uint16_t tag);

/*
 * Abandon every call a service owns.  Used when a child is removed, and for
 * every call when the coprocessor restarts or the bus leaves D0: a child
 * blocked on a call must not wait for a coprocessor that is gone.
 */
uint32_t ntasi_aop_bus_call_release_service(struct ntasi_aop_bus_call_owners *owners,
                                            uint32_t service_index);
uint32_t ntasi_aop_bus_call_release_all(struct ntasi_aop_bus_call_owners *owners);

/* -- PDO identity -------------------------------------------------------- */

/*
 * A service name may become a device-ID component only if every byte is in
 * [A-Za-z0-9_-].  This is deliberately stricter than Windows requires.
 *
 * The alternative -- sanitising by substitution -- is what makes this
 * dangerous: two different services whose names differed only in an illegal
 * byte would map to the SAME hardware ID and the wrong function driver would
 * load against the wrong EPIC channel.  Rejecting is fail-closed; the service
 * is still recorded in telemetry as rejected, so a firmware that announces a
 * name this rule refuses is visible rather than invisible.
 */
bool ntasi_aop_bus_name_is_legal(const char *name, size_t name_length);

/*
 * Build "AOP\SVC_<NAME>" with the name upper-cased, e.g.
 *   "las"       -> "AOP\SVC_LAS"
 *   "aop-audio" -> "AOP\SVC_AOP-AUDIO"
 * Fails with ERR_CAPACITY rather than truncating: a truncated hardware ID is
 * one that either matches nothing or, worse, matches something else.
 */
#define NTASI_AOP_BUS_HWID_PREFIX "AOP\\SVC_"
#define NTASI_AOP_BUS_HWID_MAX    (8u + NTASI_AOP_BUS_NAME_MAX + 1u)

int ntasi_aop_bus_hardware_id(const char *name, size_t name_length, char *out,
                              size_t capacity, size_t *out_length);

#endif /* NTASI_APPLE_AOP_BUS_CORE_H */
