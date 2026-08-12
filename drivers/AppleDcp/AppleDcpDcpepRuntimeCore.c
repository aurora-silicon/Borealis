/* SPDX-License-Identifier: MIT */
#include "AppleDcpDcpepRuntimeCore.h"

#include <string.h>

static int service_once(struct asi_dcp_dcpep_runtime *runtime,
                        struct ntasi_asc_message *message)
{
    int status;

    status = ntasi_rtkit_runtime_service(runtime->rtkit, message);
    if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
        return ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE;
    if (status == NTASI_RTKIT_RUNTIME_OK)
        return ASI_DCP_DCPEP_RUNTIME_OK;
    if (status != NTASI_RTKIT_RUNTIME_APP_MESSAGE)
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    if (message->endpoint == ASI_DCPEP_ENDPOINT)
        return ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE;
    if (runtime->ops.other_application != NULL &&
        runtime->ops.other_application(runtime->opaque, message) == 0)
        return ASI_DCP_DCPEP_RUNTIME_OK;
    /*
     * Governing rule: unrecognised is ignorable-and-logged. An endpoint this
     * runtime does not model is not this endpoint's error -- failing the
     * outstanding dcpep call because some other coprocessor service spoke
     * would make correctness depend on which services happen to be chatty.
     * Dropping the message can stall that endpoint; it cannot corrupt ours.
     */
    if (runtime->foreign_messages == 0)
        runtime->first_foreign_endpoint = (uint8_t)message->endpoint;
    runtime->foreign_messages++;
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

/*
 * Service one DCP-initiated dcpep callback: locate it, zero its reply region,
 * offer it to the consumer, then acknowledge on the context it arrived on.
 * Mirrors Asahi's dcpep_handle_cb + dcp_ack
 * (drivers/gpu/drm/apple/iomfb.c:262-291, 218-224); the only divergence is
 * that an unhandled callback is still acknowledged -- see the note on
 * asi_dcp_dcpep_runtime_call.
 */
static int dispatch_callback(struct asi_dcp_dcpep_runtime *runtime,
                             uint64_t payload)
{
    struct asi_dcpep_cb_plan plan;
    uint8_t *output;
    int status;

    status = asi_dcpep_cb_plan_build(runtime->shmem, runtime->shmem_size,
                                     payload, &plan);
    if (status == ASI_DCPEP_ERR_RANGE)
        return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
    if (status != ASI_DCPEP_OK)
        return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;

    output = NULL;
    if (plan.out_len != 0) {
        output = runtime->shmem + plan.out_offset;
        memset(output, 0, plan.out_len);
    }
    runtime->callbacks_seen++;
    if (runtime->ops.callback == NULL ||
        runtime->ops.callback(runtime->opaque, plan.tag,
                              runtime->shmem + plan.in_offset, plan.in_len,
                              output, plan.out_len) != 0) {
        if (runtime->callbacks_declined == 0)
            memcpy(runtime->last_declined_tag, plan.tag, sizeof(plan.tag));
        runtime->callbacks_declined++;
    }
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT, plan.ack_message) !=
        NTASI_RTKIT_RUNTIME_OK) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

static int wait_pump(struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime->ops.pump == NULL)
        return ASI_DCP_DCPEP_RUNTIME_OK;
    return runtime->ops.pump(runtime->opaque) == 0
               ? ASI_DCP_DCPEP_RUNTIME_OK
               : ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
}

int asi_dcp_dcpep_runtime_init(
    struct asi_dcp_dcpep_runtime *runtime,
    struct ntasi_rtkit_runtime *rtkit, uint8_t *shmem, size_t shmem_size,
    uint64_t shmem_dva,
    const struct asi_dcp_dcpep_runtime_ops *ops, void *opaque)
{
    if (runtime == NULL || rtkit == NULL || shmem == NULL || ops == NULL ||
        shmem_dva == 0 || shmem_size < ASI_DCPEP_SHMEM_SIZE ||
        ops->pump == NULL || ops->now_us == NULL ||
        rtkit->booted == false) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }
    memset(runtime, 0, sizeof(*runtime));
    runtime->rtkit = rtkit;
    runtime->ops = *ops;
    runtime->opaque = opaque;
    runtime->shmem = shmem;
    runtime->shmem_dva = shmem_dva;
    runtime->shmem_size = shmem_size;
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

int asi_dcp_dcpep_runtime_initialize(
    struct asi_dcp_dcpep_runtime *runtime)
{
    uint64_t start_us;

    if (runtime == NULL || runtime->rtkit == NULL || runtime->shmem == NULL ||
        runtime->initialized != 0 || runtime->rtkit->booted == false) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    }
    runtime->init_poll_count = 0;
    runtime->init_elapsed_us = 0;
    start_us = runtime->ops.now_us(runtime->opaque);
    memset(runtime->shmem, 0, ASI_DCPEP_SHMEM_SIZE);
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg_set_shmem(runtime->shmem_dva)) !=
        NTASI_RTKIT_RUNTIME_OK) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
    for (;;) {
        struct ntasi_asc_message message;
        int status = service_once(runtime, &message);
        uint64_t now_us;

        runtime->init_poll_count++;

        if (status == ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE) {
            if (asi_dcpep_msg_is_init_complete(message.payload)) {
                now_us = runtime->ops.now_us(runtime->opaque);
                if (now_us < start_us)
                    return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
                runtime->init_elapsed_us = now_us - start_us;
                runtime->initialized = 1;
                runtime->command_offset = 0;
                return ASI_DCP_DCPEP_RUNTIME_OK;
            }
            /* DCP may raise callbacks before InitComplete; service them
             * rather than aborting the handshake. */
            status = dispatch_callback(runtime, message.payload);
            if (status != ASI_DCP_DCPEP_RUNTIME_OK)
                return status;
        }
        if (status < 0)
            return status;
        now_us = runtime->ops.now_us(runtime->opaque);
        if (now_us < start_us)
            return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
        runtime->init_elapsed_us = now_us - start_us;
        if (runtime->init_elapsed_us >= ASI_DCP_DCPEP_INIT_TIMEOUT_US)
            return ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
        if (wait_pump(runtime) != ASI_DCP_DCPEP_RUNTIME_OK)
            return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
}

int asi_dcp_dcpep_runtime_call(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity)
{
    uint8_t *channel;
    uint32_t data_size;
    uint32_t output_offset;
    uint8_t ctx;
    bool ack;
    uint16_t message_offset;
    uint32_t message_length;
    uint32_t attempt;
    enum asi_dcpep_rx_route route;
    int status;

    if (runtime == NULL || tag == NULL || output == NULL ||
        output_capacity < output_len || runtime->initialized == 0 ||
        runtime->call_pending != 0 ||
        (input_len != 0 && input == NULL)) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }
    data_size = asi_dcpep_call_data_size(input_len, output_len);
    if (!asi_dcpep_channel_offset_valid(runtime->command_offset,
                                          data_size)) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
    }
    channel = runtime->shmem + ASI_DCPEP_CH_CMD_BASE +
              runtime->command_offset;
    memset(channel, 0, data_size);
    if (asi_dcpep_call_pack(tag, input, input_len, output_len, channel,
                               ASI_DCPEP_CALL_HDR_SIZE + input_len,
                               &data_size) != ASI_DCPEP_OK) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
    }
    runtime->call_pending = 1;
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, false,
                            (uint16_t)runtime->command_offset, data_size)) !=
        NTASI_RTKIT_RUNTIME_OK) {
        runtime->call_pending = 0;
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
    for (attempt = 0; attempt < runtime->rtkit->poll_limit; attempt++) {
        struct ntasi_asc_message message;

        status = service_once(runtime, &message);
        if (status == ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE) {
            if (asi_dcpep_msg_parse(message.payload, &ctx, &ack,
                                      &message_offset, &message_length) !=
                ASI_DCPEP_OK) {
                runtime->call_pending = 0;
                return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
            }
            if (!ack) {
                /* A DCP-initiated callback interleaved with our own
                 * outstanding call. Service it and keep waiting for the ACK
                 * (Asahi iomfb.c:330-344 does the same from its RTKit
                 * thread). */
                status = dispatch_callback(runtime, message.payload);
                if (status != ASI_DCP_DCPEP_RUNTIME_OK) {
                    runtime->call_pending = 0;
                    return status;
                }
                continue;
            }
            if (asi_dcpep_rx_classify(ctx, true, &route) != ASI_DCPEP_OK ||
                route != ASI_DCPEP_RX_ACK_CMD || message_offset != 0 ||
                message_length != 0) {
                runtime->call_pending = 0;
                return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
            }
            output_offset = asi_dcpep_call_out_off(
                ASI_DCPEP_CH_CMD_BASE + runtime->command_offset, input_len);
            if ((uint64_t)output_offset + output_len > runtime->shmem_size) {
                runtime->call_pending = 0;
                return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
            }
            memcpy(output, runtime->shmem + output_offset, output_len);
            runtime->call_pending = 0;
            return ASI_DCP_DCPEP_RUNTIME_OK;
        }
        if (status < 0) {
            runtime->call_pending = 0;
            return status;
        }
        if (wait_pump(runtime) != ASI_DCP_DCPEP_RUNTIME_OK) {
            runtime->call_pending = 0;
            return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
        }
    }
    runtime->call_pending = 0;
    return ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
}

void asi_dcp_dcpep_runtime_stop(
    struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime != NULL) {
        runtime->initialized = 0;
        runtime->call_pending = 0;
        runtime->rtkit = NULL;
        runtime->shmem = NULL;
        runtime->shmem_dva = 0;
        runtime->shmem_size = 0;
    }
}
