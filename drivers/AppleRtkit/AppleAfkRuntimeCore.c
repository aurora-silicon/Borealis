/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleAfkRuntimeCore.h"

#include <string.h>

static uint32_t load_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int send_payload(struct ntasi_afk_runtime *runtime, uint64_t payload)
{
    return runtime->ops.send(runtime->opaque, runtime->endpoint, payload) == 0
               ? NTASI_AFK_RUNTIME_OK
               : NTASI_AFK_RUNTIME_ERR_TRANSPORT;
}

static void release_buffer(struct ntasi_afk_runtime *runtime)
{
    if (runtime->buffer.cpu_address != NULL) {
        runtime->ops.release(runtime->opaque, &runtime->buffer);
    }
    memset(&runtime->buffer, 0, sizeof(runtime->buffer));
    memset(&runtime->tx, 0, sizeof(runtime->tx));
    memset(&runtime->rx, 0, sizeof(runtime->rx));
}

static bool ranges_overlap(uint32_t a, uint32_t as, uint32_t b, uint32_t bs)
{
    return (uint64_t)a < (uint64_t)b + bs && (uint64_t)b < (uint64_t)a + as;
}

static int initialize_ring(struct ntasi_afk_runtime *runtime, uint64_t payload,
                           struct ntasi_afk_runtime_ring *ring)
{
    uint32_t base;
    uint32_t size;
    uint32_t bufsz;
    uint16_t tag;

    if (ntasi_afk_initrb_parse(payload, &base, &size, &tag) != NTASI_AFK_OK ||
        runtime->buffer.cpu_address == NULL || tag != runtime->tag ||
        (base & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0 ||
        size < NTASI_AFK_RB_HDR_DATA_OFF ||
        (uint64_t)base + size > runtime->buffer.size) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    bufsz = load_u32(runtime->buffer.cpu_address + base +
                     NTASI_AFK_RB_HDR_BUFSZ_OFF);
    if (!ntasi_afk_rb_size_valid(bufsz, size) ||
        (bufsz & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    if ((load_u32(runtime->buffer.cpu_address + base +
                  NTASI_AFK_RB_HDR_RPTR_OFF) &
         (NTASI_AFK_BLOCK_SIZE - 1u)) != 0 ||
        (load_u32(runtime->buffer.cpu_address + base +
                  NTASI_AFK_RB_HDR_WPTR_OFF) &
         (NTASI_AFK_BLOCK_SIZE - 1u)) != 0) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    ring->allocation_offset = base;
    ring->allocation_size = size;
    ring->header = runtime->buffer.cpu_address + base;
    ring->data = ring->header + NTASI_AFK_RB_HDR_DATA_OFF;
    ring->size = bufsz;
    ring->ready = true;
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_afk_runtime_init(struct ntasi_afk_runtime *runtime, uint8_t endpoint,
                           const struct ntasi_afk_runtime_ops *ops,
                           void *opaque)
{
    if (runtime == NULL || ops == NULL || ops->allocate == NULL ||
        ops->release == NULL || ops->send == NULL || endpoint < 0x20u ||
        endpoint >= 0x30u) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    memset(runtime, 0, sizeof(*runtime));
    runtime->ops = *ops;
    runtime->opaque = opaque;
    runtime->endpoint = endpoint;
    runtime->state = NTASI_AFK_STATE_RESET;
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_afk_runtime_start(struct ntasi_afk_runtime *runtime)
{
    int status;

    if (runtime == NULL || runtime->state != NTASI_AFK_STATE_RESET) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    status = send_payload(runtime, ntasi_afk_msg_init());
    if (status == NTASI_AFK_RUNTIME_OK) {
        runtime->state = NTASI_AFK_STATE_INIT_SENT;
    }
    return status;
}

int ntasi_afk_runtime_handle(struct ntasi_afk_runtime *runtime,
                             uint64_t payload)
{
    uint8_t type;
    int status;

    if (runtime == NULL) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    type = ntasi_afk_rbep_type(payload);
    switch (type) {
    case NTASI_AFK_RBEP_INIT_ACK:
        if (runtime->state != NTASI_AFK_STATE_INIT_SENT) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        runtime->state = NTASI_AFK_STATE_INIT_ACKED;
        return NTASI_AFK_RUNTIME_OK;
    case NTASI_AFK_RBEP_GETBUF: {
        uint32_t size;
        uint16_t tag;

        if (runtime->state != NTASI_AFK_STATE_INIT_ACKED ||
            ntasi_afk_getbuf_parse(payload, &size, &tag) != NTASI_AFK_OK ||
            size == 0 || runtime->buffer.cpu_address != NULL) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        status = runtime->ops.allocate(runtime->opaque, size, &runtime->buffer);
        if (status != 0 || runtime->buffer.cpu_address == NULL ||
            runtime->buffer.size < size || runtime->buffer.device_address == 0 ||
            (runtime->buffer.device_address & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0 ||
            (runtime->buffer.device_address & ~NTASI_AFK_GETBUF_ACK_DVA_MASK) != 0) {
            release_buffer(runtime);
            runtime->state = NTASI_AFK_STATE_FAILED;
            return NTASI_AFK_RUNTIME_ERR_BUFFER;
        }
        runtime->tag = tag;
        status = send_payload(runtime,
                              ntasi_afk_msg_getbuf_ack(
                                  runtime->buffer.device_address));
        if (status == NTASI_AFK_RUNTIME_OK) {
            runtime->state = NTASI_AFK_STATE_BUFFER_READY;
        } else {
            release_buffer(runtime);
            runtime->state = NTASI_AFK_STATE_FAILED;
        }
        return status;
    }
    case NTASI_AFK_RBEP_INIT_TX:
    case NTASI_AFK_RBEP_INIT_RX: {
        struct ntasi_afk_runtime_ring *ring;

        if (runtime->state != NTASI_AFK_STATE_BUFFER_READY) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        ring = type == NTASI_AFK_RBEP_INIT_RX ? &runtime->rx : &runtime->tx;
        if (ring->ready) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        status = initialize_ring(runtime, payload, ring);
        if (status != NTASI_AFK_RUNTIME_OK) {
            runtime->state = NTASI_AFK_STATE_FAILED;
            return status;
        }
        if (runtime->tx.ready && runtime->rx.ready) {
            if (ranges_overlap(runtime->tx.allocation_offset,
                               runtime->tx.allocation_size,
                               runtime->rx.allocation_offset,
                               runtime->rx.allocation_size)) {
                runtime->state = NTASI_AFK_STATE_FAILED;
                return NTASI_AFK_RUNTIME_ERR_BUFFER;
            }
            status = send_payload(runtime, ntasi_afk_msg_start());
            if (status == NTASI_AFK_RUNTIME_OK) {
                runtime->state = NTASI_AFK_STATE_START_SENT;
            } else {
                runtime->state = NTASI_AFK_STATE_FAILED;
            }
            return status;
        }
        return NTASI_AFK_RUNTIME_OK;
    }
    case NTASI_AFK_RBEP_START_ACK:
        if (runtime->state != NTASI_AFK_STATE_START_SENT) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        runtime->state = NTASI_AFK_STATE_STARTED;
        return NTASI_AFK_RUNTIME_OK;
    case NTASI_AFK_RBEP_RECV:
        if (runtime->state != NTASI_AFK_STATE_STARTED) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        if (runtime->ops.read_barrier != NULL) {
            runtime->ops.read_barrier(runtime->opaque);
        }
        return load_u32(runtime->rx.header + NTASI_AFK_RB_HDR_RPTR_OFF) !=
                       load_u32(runtime->rx.header + NTASI_AFK_RB_HDR_WPTR_OFF)
                   ? NTASI_AFK_RUNTIME_DATA_READY
                   : NTASI_AFK_RUNTIME_OK;
    case NTASI_AFK_RBEP_SHUTDOWN_ACK:
        if (runtime->state != NTASI_AFK_STATE_SHUTDOWN_SENT) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        runtime->state = NTASI_AFK_STATE_STOPPED;
        return NTASI_AFK_RUNTIME_OK;
    default:
        return NTASI_AFK_RUNTIME_ERR_PROTOCOL;
    }
}

int ntasi_afk_runtime_tx(struct ntasi_afk_runtime *runtime, uint32_t channel,
                         uint32_t type, const void *payload,
                         uint32_t payload_size)
{
    ntasi_afk_txslot_t slot;
    uint32_t rptr;
    uint32_t wptr;
    uint8_t header[NTASI_AFK_QE_SIZE];
    int status;

    if (runtime == NULL || (payload == NULL && payload_size != 0)) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    if (runtime->state != NTASI_AFK_STATE_STARTED || !runtime->tx.ready) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    rptr = load_u32(runtime->tx.header + NTASI_AFK_RB_HDR_RPTR_OFF);
    wptr = load_u32(runtime->tx.header + NTASI_AFK_RB_HDR_WPTR_OFF);
    if (((rptr | wptr) & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0) {
        runtime->state = NTASI_AFK_STATE_FAILED;
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    status = ntasi_afk_tx_plan(rptr, wptr, runtime->tx.size, payload_size,
                               &slot);
    if (status == NTASI_AFK_ERR_FULL) {
        return NTASI_AFK_RUNTIME_ERR_FULL;
    }
    if (status != NTASI_AFK_OK) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    (void)ntasi_afk_qe_pack(channel, type, payload_size, header);
    if (slot.wrapped) {
        if (wptr + NTASI_AFK_QE_SIZE > runtime->tx.size) {
            return NTASI_AFK_RUNTIME_ERR_BUFFER;
        }
        memcpy(runtime->tx.data + wptr, header, sizeof(header));
    }
    memcpy(runtime->tx.data + slot.hdr_off, header, sizeof(header));
    if (payload_size != 0) {
        memcpy(runtime->tx.data + slot.data_off, payload, payload_size);
    }
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    store_u32(runtime->tx.header + NTASI_AFK_RB_HDR_WPTR_OFF,
              slot.new_wptr);
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    status = send_payload(runtime, ntasi_afk_msg_send(slot.new_wptr));
    if (status != NTASI_AFK_RUNTIME_OK) {
        runtime->state = NTASI_AFK_STATE_FAILED;
    }
    return status;
}

int ntasi_afk_runtime_rx_peek(struct ntasi_afk_runtime *runtime,
                              struct ntasi_afk_runtime_entry *entry)
{
    uint32_t rptr;
    uint32_t wptr;
    uint32_t size;
    uint32_t channel;
    uint32_t type;

    if (runtime == NULL || entry == NULL) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    if (runtime->state != NTASI_AFK_STATE_STARTED || !runtime->rx.ready) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    if (runtime->ops.read_barrier != NULL) {
        runtime->ops.read_barrier(runtime->opaque);
    }
    rptr = load_u32(runtime->rx.header + NTASI_AFK_RB_HDR_RPTR_OFF);
    wptr = load_u32(runtime->rx.header + NTASI_AFK_RB_HDR_WPTR_OFF);
    if (rptr >= runtime->rx.size || wptr >= runtime->rx.size ||
        ((rptr | wptr) & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0) {
        runtime->state = NTASI_AFK_STATE_FAILED;
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    if (rptr == wptr) {
        return NTASI_AFK_RUNTIME_OK;
    }
    if (ntasi_afk_qe_parse(runtime->rx.data + rptr, &size, &channel, &type) !=
        NTASI_AFK_OK) {
        return NTASI_AFK_RUNTIME_ERR_PROTOCOL;
    }
    if ((uint64_t)rptr + NTASI_AFK_QE_SIZE + size > runtime->rx.size) {
        rptr = 0;
        if (ntasi_afk_qe_parse(runtime->rx.data, &size, &channel, &type) !=
            NTASI_AFK_OK) {
            return NTASI_AFK_RUNTIME_ERR_PROTOCOL;
        }
        store_u32(runtime->rx.header + NTASI_AFK_RB_HDR_RPTR_OFF, 0);
    }
    if ((uint64_t)rptr + NTASI_AFK_QE_SIZE + size > runtime->rx.size) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    entry->payload = runtime->rx.data + rptr + NTASI_AFK_QE_SIZE;
    entry->size = size;
    entry->channel = channel;
    entry->type = type;
    return NTASI_AFK_RUNTIME_DATA_READY;
}

int ntasi_afk_runtime_rx_ack(struct ntasi_afk_runtime *runtime)
{
    struct ntasi_afk_runtime_entry entry;
    uint32_t rptr;
    uint32_t next;
    int status;

    status = ntasi_afk_runtime_rx_peek(runtime, &entry);
    if (status != NTASI_AFK_RUNTIME_DATA_READY) {
        return status == NTASI_AFK_RUNTIME_OK ? NTASI_AFK_RUNTIME_ERR_STATE
                                              : status;
    }
    rptr = load_u32(runtime->rx.header + NTASI_AFK_RB_HDR_RPTR_OFF);
    next = ntasi_afk_rx_advance(rptr, NTASI_AFK_QE_SIZE + entry.size,
                                runtime->rx.size);
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    store_u32(runtime->rx.header + NTASI_AFK_RB_HDR_RPTR_OFF, next);
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_afk_runtime_shutdown(struct ntasi_afk_runtime *runtime)
{
    int status;

    if (runtime == NULL || runtime->state != NTASI_AFK_STATE_STARTED) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    status = send_payload(runtime, ntasi_afk_msg_shutdown());
    if (status == NTASI_AFK_RUNTIME_OK) {
        runtime->state = NTASI_AFK_STATE_SHUTDOWN_SENT;
    }
    return status;
}

void ntasi_afk_runtime_release(struct ntasi_afk_runtime *runtime)
{
    if (runtime == NULL) {
        return;
    }
    release_buffer(runtime);
    runtime->state = NTASI_AFK_STATE_RESET;
}
