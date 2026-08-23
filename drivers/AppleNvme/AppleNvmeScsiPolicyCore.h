/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#ifndef NTASI_APPLE_NVME_SCSI_POLICY_CORE_H
#define NTASI_APPLE_NVME_SCSI_POLICY_CORE_H

#include <stdbool.h>
#include <stdint.h>

enum ntasi_apple_nvme_policy_status {
    NTASI_APPLE_NVME_POLICY_OK = 0,
    NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT = -1,
    NTASI_APPLE_NVME_POLICY_ERR_READ_ONLY_REQUIRED = -2,
};

enum ntasi_apple_nvme_scsi_action {
    NTASI_APPLE_NVME_SCSI_PASSTHROUGH = 0,
    NTASI_APPLE_NVME_SCSI_REJECT_WRITE,
    NTASI_APPLE_NVME_SCSI_COMPLETE_NOOP,
};

struct ntasi_apple_nvme_scsi_policy {
    bool read_only;
    bool read_only_required;
};

int ntasi_apple_nvme_scsi_policy_init(
    struct ntasi_apple_nvme_scsi_policy *policy,
    const char *arguments,
    bool require_read_only);

enum ntasi_apple_nvme_scsi_action ntasi_apple_nvme_scsi_policy_action(
    const struct ntasi_apple_nvme_scsi_policy *policy,
    uint8_t opcode);

uint8_t ntasi_apple_nvme_scsi_device_specific(
    const struct ntasi_apple_nvme_scsi_policy *policy);

uint8_t ntasi_apple_nvme_scsi_caching_flags(
    const struct ntasi_apple_nvme_scsi_policy *policy);

#endif
