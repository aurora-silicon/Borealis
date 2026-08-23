/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AFK_RUNTIME_CORE_H
#define NTASI_APPLE_AFK_RUNTIME_CORE_H

#include "AppleAfkCore.h"

enum ntasi_afk_runtime_result {
    NTASI_AFK_RUNTIME_OK = 0,
    NTASI_AFK_RUNTIME_DATA_READY = 1,
    NTASI_AFK_RUNTIME_ERR_ARGUMENT = -20,
    NTASI_AFK_RUNTIME_ERR_STATE = -21,
    NTASI_AFK_RUNTIME_ERR_TRANSPORT = -22,
    NTASI_AFK_RUNTIME_ERR_BUFFER = -23,
    NTASI_AFK_RUNTIME_ERR_PROTOCOL = -24,
    NTASI_AFK_RUNTIME_ERR_FULL = -25,
};

enum ntasi_afk_runtime_state {
    NTASI_AFK_STATE_RESET = 0,
    NTASI_AFK_STATE_INIT_SENT,
    NTASI_AFK_STATE_INIT_ACKED,
    NTASI_AFK_STATE_BUFFER_READY,
    NTASI_AFK_STATE_START_SENT,
    NTASI_AFK_STATE_STARTED,
    NTASI_AFK_STATE_SHUTDOWN_SENT,
    NTASI_AFK_STATE_STOPPED,
    NTASI_AFK_STATE_FAILED,
};

struct ntasi_afk_runtime_buffer {
    uint8_t *cpu_address;
    uint64_t device_address;
    size_t size;
};

struct ntasi_afk_runtime_ops {
    int (*allocate)(void *opaque, size_t size,
                    struct ntasi_afk_runtime_buffer *buffer);
    void (*release)(void *opaque, struct ntasi_afk_runtime_buffer *buffer);
    int (*send)(void *opaque, uint8_t endpoint, uint64_t payload);
    void (*read_barrier)(void *opaque);
    void (*write_barrier)(void *opaque);
};

struct ntasi_afk_runtime_ring {
    uint32_t allocation_offset;
    uint32_t allocation_size;
    uint8_t *header;
    uint8_t *data;
    uint32_t size;
    bool ready;
};

struct ntasi_afk_runtime {
    struct ntasi_afk_runtime_ops ops;
    void *opaque;
    uint8_t endpoint;
    uint16_t tag;
    enum ntasi_afk_runtime_state state;
    struct ntasi_afk_runtime_buffer buffer;
    struct ntasi_afk_runtime_ring tx;
    struct ntasi_afk_runtime_ring rx;
};

struct ntasi_afk_runtime_entry {
    const uint8_t *payload;
    uint32_t size;
    uint32_t channel;
    uint32_t type;
};

int ntasi_afk_runtime_init(struct ntasi_afk_runtime *runtime, uint8_t endpoint,
                           const struct ntasi_afk_runtime_ops *ops,
                           void *opaque);
int ntasi_afk_runtime_start(struct ntasi_afk_runtime *runtime);
int ntasi_afk_runtime_handle(struct ntasi_afk_runtime *runtime,
                             uint64_t payload);
int ntasi_afk_runtime_tx(struct ntasi_afk_runtime *runtime, uint32_t channel,
                         uint32_t type, const void *payload,
                         uint32_t payload_size);
int ntasi_afk_runtime_rx_peek(struct ntasi_afk_runtime *runtime,
                              struct ntasi_afk_runtime_entry *entry);
int ntasi_afk_runtime_rx_ack(struct ntasi_afk_runtime *runtime);
int ntasi_afk_runtime_shutdown(struct ntasi_afk_runtime *runtime);
void ntasi_afk_runtime_release(struct ntasi_afk_runtime *runtime);

#endif
