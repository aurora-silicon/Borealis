/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleDartClientAbi.h"

#include <string.h>

void ntasi_dart_client_request_init(struct ntasi_dart_client_request *request,
                                    uint16_t opcode)
{
    if (request == NULL)
        return;
    memset(request, 0, sizeof(*request));
    request->header.abi_version = NTASI_DART_CLIENT_ABI_VERSION;
    request->header.size = (uint16_t)sizeof(*request);
    request->header.opcode = opcode;
}

static int header_ok(const struct ntasi_dart_client_header *header,
                     size_t delivered, size_t expected)
{
    if (delivered != expected)
        return NTASI_DART_CLIENT_ERR_SIZE;
    if (header->abi_version != NTASI_DART_CLIENT_ABI_VERSION)
        return NTASI_DART_CLIENT_ERR_ABI_VERSION;
    if (header->size != (uint16_t)expected)
        return NTASI_DART_CLIENT_ERR_SIZE;
    if (header->opcode == 0u || header->opcode > NTASI_DART_CLIENT_OP_MAX)
        return NTASI_DART_CLIENT_ERR_OPCODE;
    return NTASI_DART_CLIENT_OK;
}

/*
 * A length is only meaningful for MAP/UNMAP. Where it is meaningful it must be
 * nonzero, a whole number of 16-KiB DART granules, and small enough that
 * iova+length cannot wrap. The wrap check is done on the caller's side of the
 * addition so it is a real overflow check rather than one that has already
 * overflowed.
 */
static int length_ok(uint64_t length)
{
    if (length == 0u)
        return NTASI_DART_CLIENT_ERR_LENGTH;
    if ((length & (NTASI_DART_CLIENT_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_CLIENT_ERR_ALIGN;
    return NTASI_DART_CLIENT_OK;
}

int ntasi_dart_client_validate_request(
    const struct ntasi_dart_client_request *request, size_t request_size)
{
    int status;

    if (request == NULL)
        return NTASI_DART_CLIENT_ERR_SIZE;
    status = header_ok(&request->header, request_size, sizeof(*request));
    if (status != NTASI_DART_CLIENT_OK)
        return status;
    if (request->reserved0 != 0u || request->reserved1 != 0u)
        return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;

    switch (request->header.opcode) {
    case NTASI_DART_CLIENT_OP_QUERY_PROVIDER:
        if (request->token != 0u || request->rid != 0u || request->sid != 0u ||
            request->physical_address != 0u || request->iova != 0u ||
            request->length != 0u || request->flags != 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        return NTASI_DART_CLIENT_OK;

    case NTASI_DART_CLIENT_OP_ACQUIRE:
        /* rid/sid are the only meaningful inputs; the provider decides
         * whether the pair names a partition it serves. */
        if (request->token != 0u || request->physical_address != 0u ||
            request->iova != 0u || request->length != 0u ||
            request->flags != 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        return NTASI_DART_CLIENT_OK;

    case NTASI_DART_CLIENT_OP_RELEASE:
    case NTASI_DART_CLIENT_OP_QUERY_STATS:
        if (request->token == 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        if (request->rid != 0u || request->sid != 0u ||
            request->physical_address != 0u || request->iova != 0u ||
            request->length != 0u || request->flags != 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        return NTASI_DART_CLIENT_OK;

    case NTASI_DART_CLIENT_OP_MAP:
        if (request->token == 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        if (request->rid != 0u || request->sid != 0u || request->iova != 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        if ((request->flags & ~NTASI_DART_CLIENT_MAP_FLAG_MASK) != 0u)
            return NTASI_DART_CLIENT_ERR_FLAGS;
        status = length_ok(request->length);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        if ((request->physical_address &
             (NTASI_DART_CLIENT_PAGE_SIZE - 1u)) != 0u)
            return NTASI_DART_CLIENT_ERR_ALIGN;
        /*
         * The 42-bit PA window, checked on both ends of the range. The
         * subtraction form avoids the addition overflowing before the
         * comparison can catch it.
         */
        if (request->physical_address >= NTASI_DART_CLIENT_PA_LIMIT ||
            request->length >
                NTASI_DART_CLIENT_PA_LIMIT - request->physical_address)
            return NTASI_DART_CLIENT_ERR_PA_WIDTH;
        return NTASI_DART_CLIENT_OK;

    case NTASI_DART_CLIENT_OP_UNMAP:
        if (request->token == 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        if (request->rid != 0u || request->sid != 0u ||
            request->physical_address != 0u || request->flags != 0u)
            return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
        status = length_ok(request->length);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        if ((request->iova & (NTASI_DART_CLIENT_PAGE_SIZE - 1u)) != 0u)
            return NTASI_DART_CLIENT_ERR_ALIGN;
        if (request->length > UINT64_MAX - request->iova)
            return NTASI_DART_CLIENT_ERR_LENGTH;
        return NTASI_DART_CLIENT_OK;

    default:
        return NTASI_DART_CLIENT_ERR_OPCODE;
    }
}

int ntasi_dart_client_validate_reply(
    const struct ntasi_dart_client_reply *reply, size_t reply_size,
    uint16_t expected_opcode)
{
    int status;

    if (reply == NULL)
        return NTASI_DART_CLIENT_ERR_SIZE;
    status = header_ok(&reply->header, reply_size, sizeof(*reply));
    if (status != NTASI_DART_CLIENT_OK)
        return status;
    if (reply->header.opcode != expected_opcode)
        return NTASI_DART_CLIENT_ERR_OPCODE;
    if (reply->reserved0 != 0u)
        return NTASI_DART_CLIENT_ERR_RESERVED_FIELD;
    return NTASI_DART_CLIENT_OK;
}

int ntasi_dart_client_validate_map_reply(
    const struct ntasi_dart_client_reply *reply, size_t reply_size,
    uint64_t requested_length, uint64_t partition_base,
    uint64_t partition_length)
{
    int status;

    status = ntasi_dart_client_validate_reply(reply, reply_size,
                                              NTASI_DART_CLIENT_OP_MAP);
    if (status != NTASI_DART_CLIENT_OK)
        return status;
    if (reply->core_status != NTASI_DART_CLIENT_OK)
        return reply->core_status;

    /*
     * A zero-length partition means the caller never learned its geometry
     * from ACQUIRE, so it has nothing to validate against. Refuse rather than
     * accept an unvalidatable IOVA.
     */
    if (partition_length == 0u)
        return NTASI_DART_CLIENT_ERR_PARTITION;

    status = length_ok(reply->length);
    if (status != NTASI_DART_CLIENT_OK)
        return status;
    if (reply->length != requested_length)
        return NTASI_DART_CLIENT_ERR_LENGTH;
    if ((reply->iova & (NTASI_DART_CLIENT_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_CLIENT_ERR_ALIGN;
    if (reply->iova < partition_base)
        return NTASI_DART_CLIENT_ERR_PARTITION;
    /* Overflow-safe containment: offset then remaining-space comparison. */
    {
        uint64_t offset = reply->iova - partition_base;

        if (offset >= partition_length ||
            reply->length > partition_length - offset)
            return NTASI_DART_CLIENT_ERR_PARTITION;
    }
    return NTASI_DART_CLIENT_OK;
}

const char *ntasi_dart_client_status_text(int status)
{
    switch (status) {
    case NTASI_DART_CLIENT_OK:
        return "ok";
    case NTASI_DART_CLIENT_ERR_ABI_VERSION:
        return "DART client ABI version mismatch";
    case NTASI_DART_CLIENT_ERR_SIZE:
        return "request/reply size mismatch";
    case NTASI_DART_CLIENT_ERR_OPCODE:
        return "unknown or mismatched opcode";
    case NTASI_DART_CLIENT_ERR_RESERVED_FIELD:
        return "a field that must be zero for this opcode was nonzero";
    case NTASI_DART_CLIENT_ERR_NOT_READY:
        return "provider has not adopted the SID-1 domain";
    case NTASI_DART_CLIENT_ERR_ALIGN:
        return "address or length is not 16-KiB aligned";
    case NTASI_DART_CLIENT_ERR_PA_WIDTH:
        return "physical address exceeds the DART's 42-bit PA width";
    case NTASI_DART_CLIENT_ERR_FLAGS:
        return "unrecognized map permission flags";
    case NTASI_DART_CLIENT_ERR_TLB_TIMEOUT:
        return "T8110 SID-1 TLB flush did not complete";
    case NTASI_DART_CLIENT_ERR_PARTITION:
        return "IOVA is outside the client's partition";
    case NTASI_DART_CLIENT_ERR_LENGTH:
        return "zero or mismatched length";
    /* Pass-through from ntasi_dart_wireless_core.h, by name rather than by
     * bare integer -- these are persisted in client telemetry. */
    case NTASI_DART_CLIENT_ERR_CORE_ARGUMENT:
        return "provider core: bad argument";
    case NTASI_DART_CLIENT_ERR_CORE_ALIGN:
        return "provider core: alignment";
    case NTASI_DART_CLIENT_ERR_CORE_UNSUPPORTED:
        return "provider core: unsupported rid/sid pair";
    case NTASI_DART_CLIENT_ERR_CORE_DUPLICATE:
        return "provider core: a client already holds this rid";
    case NTASI_DART_CLIENT_ERR_CORE_STALE_TOKEN:
        return "provider core: stale client token";
    case NTASI_DART_CLIENT_ERR_CORE_BUSY:
        return "provider core: busy";
    case NTASI_DART_CLIENT_ERR_CORE_QUOTA:
        return "provider core: partition quota exhausted";
    case NTASI_DART_CLIENT_ERR_CORE_CAPACITY:
        return "provider core: allocation table full";
    case NTASI_DART_CLIENT_ERR_CORE_STALE_HANDLE:
        return "provider core: stale allocation handle";
    case NTASI_DART_CLIENT_ERR_CORE_OWNER:
        return "provider core: wrong owner";
    case NTASI_DART_CLIENT_ERR_CORE_STATE:
        return "provider core: bad state";
    case NTASI_DART_CLIENT_ERR_CORE_TRANSITION:
        return "provider core: illegal state transition";
    default:
        return "unrecognized status";
    }
}

const char *ntasi_dart_client_step_text(int step)
{
    switch (step) {
    case NTASI_DART_CLIENT_STEP_NOT_ATTEMPTED:
        return "the DART client path was never entered";
    case NTASI_DART_CLIENT_STEP_TARGET_CREATE_FAILED:
        return "WdfIoTargetCreate failed";
    case NTASI_DART_CLIENT_STEP_INTERFACE_ABSENT:
        return "no DART provider interface is published";
    case NTASI_DART_CLIENT_STEP_ARRIVAL_TIMEOUT:
        return "no DART provider arrived within the bounded wait";
    case NTASI_DART_CLIENT_STEP_TARGET_OPEN_FAILED:
        return "WdfIoTargetOpen on the published interface failed";
    case NTASI_DART_CLIENT_STEP_TARGET_OPEN:
        return "the provider target is open; no request was sent";
    case NTASI_DART_CLIENT_STEP_ACQUIRE_TRANSPORT_FAILED:
        return "the acquire IRP failed in transport and produced NO reply -- "
               "with 0xC0000010 the provider has no route for "
               "IRP_MJ_INTERNAL_DEVICE_CONTROL and its handler never ran";
    case NTASI_DART_CLIENT_STEP_ACQUIRE_SHORT_REPLY:
        return "the acquire reply was the wrong size";
    case NTASI_DART_CLIENT_STEP_ACQUIRE_MALFORMED_REPLY:
        return "the acquire reply failed structural validation";
    case NTASI_DART_CLIENT_STEP_ACQUIRE_REFUSED:
        return "the provider answered and refused; core_status says why";
    case NTASI_DART_CLIENT_STEP_GEOMETRY_MISMATCH:
        return "the provider's granule/PA width/partition disagrees with this "
               "build";
    case NTASI_DART_CLIENT_STEP_ACQUIRED:
        return "acquired";
    default:
        return "unrecognized step";
    }
}
