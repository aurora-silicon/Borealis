/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_DCPEP_RUNTIME_CORE_H
#define ASI_APPLE_DCP_DCPEP_RUNTIME_CORE_H

#include "AppleDcpDcpepCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

enum asi_dcp_dcpep_runtime_status {
    ASI_DCP_DCPEP_RUNTIME_OK = 0,
    ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE = 1,
    ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE = 2,
    ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT = -180,
    ASI_DCP_DCPEP_RUNTIME_ERR_STATE = -181,
    ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT = -182,
    ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT = -183,
    ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL = -184,
    ASI_DCP_DCPEP_RUNTIME_ERR_RANGE = -185,
    ASI_DCP_DCPEP_RUNTIME_ERR_FIRMWARE = -186,
};

struct asi_dcp_dcpep_runtime_ops {
    /* Called after an empty mailbox poll; must be bounded and non-blocking. */
    int (*pump)(void *opaque);
    /* Optional handler for another RTKit application endpoint consumed while
     * a dcpep call is waiting. */
    int (*other_application)(void *opaque,
                             const struct ntasi_asc_message *message);
};

struct asi_dcp_dcpep_runtime {
    struct ntasi_rtkit_runtime *rtkit;
    struct asi_dcp_dcpep_runtime_ops ops;
    void *opaque;
    uint8_t *shmem;
    uint64_t shmem_dva;
    size_t shmem_size;
    uint32_t command_offset;
    uint8_t initialized;
    uint8_t call_pending;
};

/* The caller owns the 1 MiB DART-mapped allocation.  This layer only writes
 * the dcpep shared memory and sends endpoint 0x37 RTKit messages. */
int asi_dcp_dcpep_runtime_init(
    struct asi_dcp_dcpep_runtime *runtime,
    struct ntasi_rtkit_runtime *rtkit, uint8_t *shmem, size_t shmem_size,
    uint64_t shmem_dva,
    const struct asi_dcp_dcpep_runtime_ops *ops, void *opaque);

/* Send SetShmem and wait for InitComplete. */
int asi_dcp_dcpep_runtime_initialize(
    struct asi_dcp_dcpep_runtime *runtime);

/* Synchronous command-channel call.  The response is copied from the shared
 * channel only after the DCP ACK has arrived. */
int asi_dcp_dcpep_runtime_call(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity);

void asi_dcp_dcpep_runtime_stop(
    struct asi_dcp_dcpep_runtime *runtime);

#endif
