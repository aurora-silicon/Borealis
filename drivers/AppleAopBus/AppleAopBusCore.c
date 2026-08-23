/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleAopBusCore.h"

/* -- helpers ------------------------------------------------------------- */

static bool ntasi_aop_bus_endpoint_is_afk(uint8_t endpoint)
{
    return endpoint >= NTASI_AOP_BUS_EP_FIRST &&
           endpoint < (NTASI_AOP_BUS_EP_FIRST + NTASI_AOP_BUS_EP_COUNT);
}

static bool ntasi_aop_bus_names_equal(const char *left, size_t left_length,
                                      const char *right, size_t right_length)
{
    size_t i;

    if (left_length != right_length)
        return false;
    for (i = 0; i < left_length; i++) {
        if (left[i] != right[i])
            return false;
    }
    return true;
}

/* -- PDO identity -------------------------------------------------------- */

bool ntasi_aop_bus_name_is_legal(const char *name, size_t name_length)
{
    size_t i;

    if (name == NULL)
        return false;
    if (name_length == 0 || name_length > NTASI_AOP_BUS_NAME_MAX)
        return false;

    for (i = 0; i < name_length; i++) {
        char c = name[i];

        if (c >= 'A' && c <= 'Z')
            continue;
        if (c >= 'a' && c <= 'z')
            continue;
        if (c >= '0' && c <= '9')
            continue;
        if (c == '_' || c == '-')
            continue;
        return false;
    }
    return true;
}

int ntasi_aop_bus_hardware_id(const char *name, size_t name_length, char *out,
                              size_t capacity, size_t *out_length)
{
    static const char prefix[] = NTASI_AOP_BUS_HWID_PREFIX;
    const size_t prefix_length = sizeof(prefix) - 1u;
    size_t i;

    if (out == NULL || out_length == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (!ntasi_aop_bus_name_is_legal(name, name_length))
        return NTASI_AOP_BUS_ERR_MALFORMED;
    /* +1 for the terminating NUL. */
    if (capacity < prefix_length + name_length + 1u)
        return NTASI_AOP_BUS_ERR_CAPACITY;

    for (i = 0; i < prefix_length; i++)
        out[i] = prefix[i];
    for (i = 0; i < name_length; i++) {
        char c = name[i];

        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        out[prefix_length + i] = c;
    }
    out[prefix_length + name_length] = '\0';

    *out_length = prefix_length + name_length;
    return NTASI_AOP_BUS_OK;
}

/* -- the service registry ------------------------------------------------ */

void ntasi_aop_bus_registry_init(struct ntasi_aop_bus_registry *registry)
{
    size_t i;
    size_t j;

    if (registry == NULL)
        return;

    for (i = 0; i < NTASI_AOP_BUS_MAX_SERVICES; i++) {
        struct ntasi_aop_bus_service *service = &registry->services[i];

        for (j = 0; j <= NTASI_AOP_BUS_NAME_MAX; j++)
            service->name[j] = '\0';
        service->name_length = 0;
        service->endpoint = 0;
        service->channel = 0;
        service->present = false;
        service->ever_present = false;
        service->generation = 0;
        service->announce_count = 0;
        service->readdress_count = 0;
        service->reports_routed = 0;
        service->reports_dropped_unclaimed = 0;
    }

    registry->count = 0;
    registry->generation = 0;
    registry->scanning = false;
    registry->announcements_seen = 0;
    registry->announcements_rejected = 0;
    registry->services_lost = 0;
}

int ntasi_aop_bus_registry_begin_scan(struct ntasi_aop_bus_registry *registry)
{
    if (registry == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    /*
     * Refused rather than counted.  A second BeginScan without an EndScan means
     * the caller lost track of a coprocessor restart; continuing would retain
     * services that are gone and leave their PDOs present forever.
     */
    if (registry->scanning)
        return NTASI_AOP_BUS_ERR_STATE;

    registry->generation++;
    registry->scanning = true;
    return NTASI_AOP_BUS_OK;
}

int ntasi_aop_bus_registry_announce(struct ntasi_aop_bus_registry *registry,
                                    const char *name, size_t name_length,
                                    uint8_t endpoint, uint32_t channel,
                                    enum ntasi_aop_bus_announce_result *out_result,
                                    uint32_t *out_index)
{
    struct ntasi_aop_bus_service *service;
    uint32_t index;
    size_t i;

    if (registry == NULL || out_result == NULL || out_index == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;

    registry->announcements_seen++;

    if (!ntasi_aop_bus_endpoint_is_afk(endpoint)) {
        registry->announcements_rejected++;
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    }
    /*
     * A name that cannot become a device-ID component cannot be given a PDO.
     * Rejecting is fail-closed; sanitising by substitution would let two
     * different services collapse onto one hardware ID and load the wrong
     * function driver against the wrong EPIC channel.
     */
    if (!ntasi_aop_bus_name_is_legal(name, name_length)) {
        registry->announcements_rejected++;
        return NTASI_AOP_BUS_ERR_MALFORMED;
    }

    /* IDENTITY IS THE NAME.  A known name never creates a second service. */
    for (index = 0; index < registry->count; index++) {
        service = &registry->services[index];
        if (!ntasi_aop_bus_names_equal(service->name, service->name_length, name,
                                       name_length))
            continue;

        service->announce_count++;
        service->generation = registry->generation;

        if (service->endpoint != endpoint || service->channel != channel) {
            service->endpoint = endpoint;
            service->channel = channel;
            service->readdress_count++;
            service->present = true;
            service->ever_present = true;
            *out_result = NTASI_AOP_BUS_ANNOUNCE_READDRESSED;
        } else if (!service->present) {
            service->present = true;
            service->ever_present = true;
            *out_result = NTASI_AOP_BUS_ANNOUNCE_REVIVED;
        } else {
            *out_result = NTASI_AOP_BUS_ANNOUNCE_UNCHANGED;
        }
        *out_index = index;
        return NTASI_AOP_BUS_OK;
    }

    if (registry->count >= NTASI_AOP_BUS_MAX_SERVICES) {
        registry->announcements_rejected++;
        return NTASI_AOP_BUS_ERR_CAPACITY;
    }

    index = registry->count;
    service = &registry->services[index];
    for (i = 0; i < name_length; i++)
        service->name[i] = name[i];
    service->name[name_length] = '\0';
    service->name_length = (uint8_t)name_length;
    service->endpoint = endpoint;
    service->channel = channel;
    service->present = true;
    service->ever_present = true;
    service->generation = registry->generation;
    service->announce_count = 1;
    service->readdress_count = 0;
    service->reports_routed = 0;
    service->reports_dropped_unclaimed = 0;
    registry->count++;

    *out_result = NTASI_AOP_BUS_ANNOUNCE_NEW;
    *out_index = index;
    return NTASI_AOP_BUS_OK;
}

int ntasi_aop_bus_registry_end_scan(struct ntasi_aop_bus_registry *registry,
                                    uint32_t *out_lost)
{
    uint32_t lost = 0;
    uint32_t index;

    if (registry == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (!registry->scanning)
        return NTASI_AOP_BUS_ERR_STATE;

    for (index = 0; index < registry->count; index++) {
        struct ntasi_aop_bus_service *service = &registry->services[index];

        if (!service->present)
            continue;
        if (service->generation == registry->generation)
            continue;
        /*
         * Present in the registry but not re-announced in this scan: the
         * coprocessor no longer offers it.  The entry KEEPS its identity and
         * its sticky ever_present, so if the service comes back it revives the
         * same PDO rather than creating a second one.
         */
        service->present = false;
        lost++;
    }

    registry->services_lost += lost;
    registry->scanning = false;
    if (out_lost != NULL)
        *out_lost = lost;
    return NTASI_AOP_BUS_OK;
}

const struct ntasi_aop_bus_service *
ntasi_aop_bus_registry_find_by_name(const struct ntasi_aop_bus_registry *registry,
                                    const char *name, size_t name_length)
{
    uint32_t index;

    if (registry == NULL || name == NULL)
        return NULL;

    for (index = 0; index < registry->count; index++) {
        const struct ntasi_aop_bus_service *service = &registry->services[index];

        if (ntasi_aop_bus_names_equal(service->name, service->name_length, name,
                                      name_length))
            return service;
    }
    return NULL;
}

const struct ntasi_aop_bus_service *
ntasi_aop_bus_registry_find_by_address(const struct ntasi_aop_bus_registry *registry,
                                       uint8_t endpoint, uint32_t channel)
{
    uint32_t index;

    if (registry == NULL)
        return NULL;

    for (index = 0; index < registry->count; index++) {
        const struct ntasi_aop_bus_service *service = &registry->services[index];

        /*
         * BOTH must match.  Channels are only unique within an endpoint, so a
         * channel-only match would deliver one service's samples to another.
         */
        if (!service->present)
            continue;
        if (service->endpoint == endpoint && service->channel == channel)
            return service;
    }
    return NULL;
}

/* -- inbound routing ----------------------------------------------------- */

int ntasi_aop_bus_route(const struct ntasi_aop_bus_registry *registry,
                        uint8_t endpoint, uint32_t channel, uint8_t category,
                        uint16_t subtype, uint16_t tag,
                        struct ntasi_aop_bus_decision *out)
{
    if (registry == NULL || out == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;

    out->action = NTASI_AOP_BUS_ACT_UNKNOWN;
    out->service_index = 0;
    out->tag = 0;

    if (category == NTASI_AOP_BUS_CATEGORY_REPORT) {
        if (subtype == NTASI_AOP_BUS_SUBTYPE_STD_SERVICE) {
            out->action = NTASI_AOP_BUS_ACT_ANNOUNCE;
            return NTASI_AOP_BUS_OK;
        }
        if (subtype == NTASI_AOP_BUS_SUBTYPE_FAKEHID_REPORT) {
            uint32_t index;

            for (index = 0; index < registry->count; index++) {
                const struct ntasi_aop_bus_service *service =
                    &registry->services[index];

                if (!service->present)
                    continue;
                if (service->endpoint != endpoint || service->channel != channel)
                    continue;
                out->action = NTASI_AOP_BUS_ACT_REPORT;
                out->service_index = index;
                return NTASI_AOP_BUS_OK;
            }
            /*
             * A sample for an address no announcement claimed.  Named rather
             * than dropped: it is either a service that announced before this
             * driver started draining, or a firmware behaviour nobody has
             * documented.  Either way the count is the evidence.
             */
            out->action = NTASI_AOP_BUS_ACT_UNCLAIMED;
            return NTASI_AOP_BUS_OK;
        }
        return NTASI_AOP_BUS_OK; /* ACT_UNKNOWN */
    }

    if (category == NTASI_AOP_BUS_CATEGORY_REPLY) {
        if (subtype != NTASI_AOP_BUS_SUBTYPE_RETCODE &&
            subtype != NTASI_AOP_BUS_SUBTYPE_RETCODE_PAYLOAD &&
            subtype != NTASI_AOP_BUS_SUBTYPE_STRING)
            return NTASI_AOP_BUS_OK; /* ACT_UNKNOWN */

        /*
         * tag = index + 1, so 0 means "none" and anything past the table is
         * malformed.  aop.rs:438 tests `tag - 1 > self.calls.len()`, which
         * admits tag == len + 1 and indexes one past the array; this uses the
         * inclusive bound and rejects it, exactly as
         * ../AppleAopAudio/AppleAopAfkCore.h documents for its own table.
         */
        if (tag == 0 || tag > NTASI_AOP_BUS_MAX_CALLS)
            return NTASI_AOP_BUS_ERR_MALFORMED;

        out->action = NTASI_AOP_BUS_ACT_COMPLETE;
        out->tag = tag;
        return NTASI_AOP_BUS_OK;
    }

    return NTASI_AOP_BUS_OK; /* ACT_UNKNOWN */
}

/* -- tag ownership ------------------------------------------------------- */

void ntasi_aop_bus_call_owners_init(struct ntasi_aop_bus_call_owners *owners)
{
    size_t i;

    if (owners == NULL)
        return;
    for (i = 0; i < NTASI_AOP_BUS_MAX_CALLS; i++) {
        owners->slots[i].in_use = false;
        owners->slots[i].service_index = 0;
        owners->slots[i].generation = 0;
    }
}

int ntasi_aop_bus_call_claim(struct ntasi_aop_bus_call_owners *owners, uint16_t tag,
                             uint32_t service_index, uint32_t generation)
{
    if (owners == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (tag == 0 || tag > NTASI_AOP_BUS_MAX_CALLS)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (service_index >= NTASI_AOP_BUS_MAX_SERVICES)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (owners->slots[tag - 1u].in_use)
        return NTASI_AOP_BUS_ERR_STATE;

    owners->slots[tag - 1u].in_use = true;
    owners->slots[tag - 1u].service_index = service_index;
    owners->slots[tag - 1u].generation = generation;
    return NTASI_AOP_BUS_OK;
}

int ntasi_aop_bus_call_verify(const struct ntasi_aop_bus_call_owners *owners,
                              uint16_t tag, uint32_t service_index)
{
    if (owners == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (tag == 0 || tag > NTASI_AOP_BUS_MAX_CALLS)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (!owners->slots[tag - 1u].in_use)
        return NTASI_AOP_BUS_ERR_NOT_FOUND;
    if (owners->slots[tag - 1u].service_index != service_index)
        return NTASI_AOP_BUS_ERR_MISMATCH;
    return NTASI_AOP_BUS_OK;
}

int ntasi_aop_bus_call_release(struct ntasi_aop_bus_call_owners *owners, uint16_t tag)
{
    if (owners == NULL)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (tag == 0 || tag > NTASI_AOP_BUS_MAX_CALLS)
        return NTASI_AOP_BUS_ERR_ARGUMENT;
    if (!owners->slots[tag - 1u].in_use)
        return NTASI_AOP_BUS_ERR_NOT_FOUND;

    owners->slots[tag - 1u].in_use = false;
    owners->slots[tag - 1u].service_index = 0;
    owners->slots[tag - 1u].generation = 0;
    return NTASI_AOP_BUS_OK;
}

uint32_t ntasi_aop_bus_call_release_service(struct ntasi_aop_bus_call_owners *owners,
                                            uint32_t service_index)
{
    uint32_t released = 0;
    size_t i;

    if (owners == NULL)
        return 0;
    for (i = 0; i < NTASI_AOP_BUS_MAX_CALLS; i++) {
        if (!owners->slots[i].in_use)
            continue;
        if (owners->slots[i].service_index != service_index)
            continue;
        owners->slots[i].in_use = false;
        owners->slots[i].service_index = 0;
        owners->slots[i].generation = 0;
        released++;
    }
    return released;
}

uint32_t ntasi_aop_bus_call_release_all(struct ntasi_aop_bus_call_owners *owners)
{
    uint32_t released = 0;
    size_t i;

    if (owners == NULL)
        return 0;
    for (i = 0; i < NTASI_AOP_BUS_MAX_CALLS; i++) {
        if (!owners->slots[i].in_use)
            continue;
        owners->slots[i].in_use = false;
        owners->slots[i].service_index = 0;
        owners->slots[i].generation = 0;
        released++;
    }
    return released;
}
