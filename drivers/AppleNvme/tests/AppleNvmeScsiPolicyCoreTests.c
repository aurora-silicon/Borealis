/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "../AppleNvmeScsiPolicyCore.h"

#include <stdio.h>

static int failures;

static void
check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

static void
test_parse(void)
{
    struct ntasi_apple_nvme_scsi_policy policy;

    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "profile=modern;sart=2", false) ==
              NTASI_APPLE_NVME_POLICY_OK && !policy.read_only,
          "standard package remains writable");
    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "profile=modern;sart=2;readonly=1", true) ==
              NTASI_APPLE_NVME_POLICY_OK && policy.read_only &&
              policy.read_only_required,
          "validation package accepts exact read-only token");
    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "profile=modern;sart=2", true) ==
              NTASI_APPLE_NVME_POLICY_ERR_READ_ONLY_REQUIRED,
          "validation package fails closed without token");
    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "profile=modern;sart=2;readonly=0", true) ==
              NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT,
          "readonly=0 is not accepted by validation package");
    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "xreadonly=1;profile=modern;sart=2", true) ==
              NTASI_APPLE_NVME_POLICY_ERR_READ_ONLY_REQUIRED,
          "read-only token must be a complete field");
    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "readonly=1;readonly=1", true) ==
              NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT,
          "duplicate read-only tokens are rejected");
}

static void
test_actions(void)
{
    static const uint8_t writes[] = {0x0a, 0x2a, 0xaa, 0x8a};
    static const uint8_t flushes[] = {0x35, 0x91};
    struct ntasi_apple_nvme_scsi_policy policy;
    size_t index;

    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, "readonly=1", true) == NTASI_APPLE_NVME_POLICY_OK,
          "read-only policy initializes");
    for (index = 0; index < sizeof(writes); ++index) {
        check(ntasi_apple_nvme_scsi_policy_action(&policy, writes[index]) ==
                  NTASI_APPLE_NVME_SCSI_REJECT_WRITE,
              "all WRITE CDB widths are rejected");
    }
    for (index = 0; index < sizeof(flushes); ++index) {
        check(ntasi_apple_nvme_scsi_policy_action(&policy, flushes[index]) ==
                  NTASI_APPLE_NVME_SCSI_COMPLETE_NOOP,
              "synchronize-cache CDBs are no-op success");
    }
    check(ntasi_apple_nvme_scsi_policy_action(&policy, 0x28) ==
              NTASI_APPLE_NVME_SCSI_PASSTHROUGH,
          "READ(10) remains enabled");
    check(ntasi_apple_nvme_scsi_device_specific(&policy) == 0x80,
          "mode-sense write-protect bit is set");
    check(ntasi_apple_nvme_scsi_caching_flags(&policy) == 0,
          "mode-sense WCE bit is clear");

    check(ntasi_apple_nvme_scsi_policy_init(
              &policy, NULL, false) == NTASI_APPLE_NVME_POLICY_OK,
          "standard policy accepts absent argument string");
    check(ntasi_apple_nvme_scsi_policy_action(&policy, 0x2a) ==
              NTASI_APPLE_NVME_SCSI_PASSTHROUGH,
          "standard policy preserves the QEMU write proof");
    check(ntasi_apple_nvme_scsi_caching_flags(&policy) == 0x04,
          "standard policy continues to advertise WCE");
}

int
main(void)
{
    test_parse();
    test_actions();
    if (failures != 0)
        return 1;
    puts("apple-nvme-scsi-policy: fail-closed read-only contract passed");
    return 0;
}
