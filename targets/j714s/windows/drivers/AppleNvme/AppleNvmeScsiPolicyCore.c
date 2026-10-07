/* SPDX-License-Identifier: MIT */

#include "AppleNvmeScsiPolicyCore.h"

#include <stddef.h>
#include <string.h>

#define NTASI_SCSIOP_WRITE6               0x0au
#define NTASI_SCSIOP_WRITE10              0x2au
#define NTASI_SCSIOP_SYNCHRONIZE_CACHE10  0x35u
#define NTASI_SCSIOP_WRITE16              0x8au
#define NTASI_SCSIOP_SYNCHRONIZE_CACHE16  0x91u
#define NTASI_SCSIOP_WRITE12              0xaau

static bool
token_equal(const char *token, size_t token_length, const char *expected)
{
    size_t expected_length = strlen(expected);

    return token_length == expected_length &&
           memcmp(token, expected, token_length) == 0;
}

static bool
token_starts_with(const char *token, size_t token_length, const char *prefix)
{
    size_t prefix_length = strlen(prefix);

    return token_length >= prefix_length &&
           memcmp(token, prefix, prefix_length) == 0;
}

int
ntasi_apple_nvme_scsi_policy_init(
    struct ntasi_apple_nvme_scsi_policy *policy,
    const char *arguments,
    bool require_read_only)
{
    const char *cursor;
    bool seen_read_only = false;

    if (policy == NULL)
        return NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT;
    policy->read_only = false;
    policy->read_only_required = require_read_only;

    cursor = arguments;
    while (cursor != NULL && *cursor != '\0') {
        const char *end = strchr(cursor, ';');
        size_t length = end == NULL ? strlen(cursor) : (size_t)(end - cursor);

        if (token_starts_with(cursor, length, "readonly=")) {
            if (seen_read_only ||
                (!token_equal(cursor, length, "readonly=1") &&
                 !token_equal(cursor, length, "readonly=0")))
                return NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT;
            seen_read_only = true;
            policy->read_only = token_equal(cursor, length, "readonly=1");
        }
        cursor = end == NULL ? NULL : end + 1;
    }

    if (require_read_only && !policy->read_only)
        return NTASI_APPLE_NVME_POLICY_ERR_READ_ONLY_REQUIRED;
    return NTASI_APPLE_NVME_POLICY_OK;
}

enum ntasi_apple_nvme_scsi_action
ntasi_apple_nvme_scsi_policy_action(
    const struct ntasi_apple_nvme_scsi_policy *policy,
    uint8_t opcode)
{
    if (policy == NULL || !policy->read_only)
        return NTASI_APPLE_NVME_SCSI_PASSTHROUGH;

    switch (opcode) {
    case NTASI_SCSIOP_WRITE6:
    case NTASI_SCSIOP_WRITE10:
    case NTASI_SCSIOP_WRITE12:
    case NTASI_SCSIOP_WRITE16:
        return NTASI_APPLE_NVME_SCSI_REJECT_WRITE;
    case NTASI_SCSIOP_SYNCHRONIZE_CACHE10:
    case NTASI_SCSIOP_SYNCHRONIZE_CACHE16:
        return NTASI_APPLE_NVME_SCSI_COMPLETE_NOOP;
    default:
        return NTASI_APPLE_NVME_SCSI_PASSTHROUGH;
    }
}

uint8_t
ntasi_apple_nvme_scsi_device_specific(
    const struct ntasi_apple_nvme_scsi_policy *policy)
{
    return policy != NULL && policy->read_only ? 0x80u : 0u;
}

uint8_t
ntasi_apple_nvme_scsi_caching_flags(
    const struct ntasi_apple_nvme_scsi_policy *policy)
{
    return policy != NULL && policy->read_only ? 0u : 0x04u;
}
