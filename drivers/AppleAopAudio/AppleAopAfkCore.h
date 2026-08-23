/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_AFK_CORE_H
#define NTASI_APPLE_AOP_AFK_CORE_H

/*
 * AOP-flavour AFK ring transport, host-testable seam.
 *
 * Clean-room C reimplementation of the ring/doorbell behaviour documented by
 * drivers/soc/apple/aop.rs at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd, cross-checked against the
 * MIT-licensed m1n1 proxyclient AFK/EPIC modules.  See LICENSES.md.
 *
 * ==========================================================================
 * WHY THIS IS NOT ../AppleRtkit/AppleAfkCore
 * ==========================================================================
 * That module is the DCP flavour and it is right for DCP.  The AOP's AFK is
 * the same idea with four concrete differences, every one of which is silent
 * when got wrong:
 *
 *  1. The ring header stride is NOT the fixed 0x40 AppleAfkCore assumes.  The
 *     AOP derives it: block_size = (initrb_size - bufsz) / 3, with bufsz read
 *     out of the first u32 of the shared buffer (aop.rs:252-263).  For DCP the
 *     arithmetic happens to yield 0x40; nothing guarantees that here.
 *  2. GETBUF's size field is decoded with a different expression from
 *     INIT_RX/INIT_TX's, and both appear in aop.rs (:312 vs :254-255).  They
 *     are not interchangeable.
 *  3. Queue entries accept two magics, " POI" and " POA" (aop.rs:62-63,
 *     :351-375).  AppleAfkCore only knows " POI".
 *  4. The wrap rule is expressed against buf_size rather than the DCP
 *     tx-plan's, and the RX side rewinds *after* reading a header it then
 *     re-reads at offset 0.
 *
 * The doorbell opcode values are also AOP's own (0x80/0x89/0x8a/0x8b/0x8c/
 * 0x85/0x86/0xa2/0xc1 inbound; 0xa0/0xa1/0xa3/0xc0 outbound).
 *
 * No MMIO, no WDK dependency, no allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAopAudioCore.h"

/* Queue-entry header: magic, size, channel, type -- four LE u32. */
#define NTASI_AOP_QE_SIZE      16u
#define NTASI_AOP_QE_OFF_MAGIC   0x00u
#define NTASI_AOP_QE_OFF_SIZE    0x04u
#define NTASI_AOP_QE_OFF_CHANNEL 0x08u
#define NTASI_AOP_QE_OFF_TYPE    0x0cu

/* Outbound doorbell opcodes (aop.rs:47-51). */
#define NTASI_AOP_AFK_MSG_INIT_ACK    0xa0u
#define NTASI_AOP_AFK_MSG_GET_BUF_ACK 0xa1u
#define NTASI_AOP_AFK_MSG_START       0xa3u
#define NTASI_AOP_AFK_MSG_SHUTDOWN    0xc0u

/* GETBUF_ACK carries a DVA in the low 48 bits alongside the opcode. */
#define NTASI_AOP_AFK_DVA_MASK 0x0000ffffffffffffull

/* -- doorbell codec ------------------------------------------------------ */

uint32_t ntasi_aop_afk_msg_opcode(uint64_t msg);

uint64_t ntasi_aop_afk_msg_init(void);
uint64_t ntasi_aop_afk_msg_init_ack(void);
uint64_t ntasi_aop_afk_msg_start(void);
uint64_t ntasi_aop_afk_msg_shutdown(void);
uint64_t ntasi_aop_afk_msg_send(uint32_t wptr);

/* Fails when the DVA does not fit the 48-bit field the opcode leaves free. */
int ntasi_aop_afk_msg_getbuf_ack(uint64_t dva, uint64_t *out);

/* GETBUF: aop.rs:312, size = ((msg & 0xFFFF0000) >> 16) * 0x40. */
uint32_t ntasi_aop_afk_getbuf_size(uint64_t msg);

/* -- ring geometry ------------------------------------------------------- */

struct ntasi_aop_afk_ring {
    uint32_t offset;     /* byte offset of this ring inside the shared buffer */
    uint32_t block_size; /* stride between bufsz / rptr / wptr / data          */
    uint32_t buf_size;   /* usable data bytes                                 */
};

/*
 * Derive a ring from an INIT_RX / INIT_TX doorbell plus the bufsz word the
 * coprocessor already wrote at shared[offset] (aop.rs:252-263).
 *
 * `shared_size` is the size of the GETBUF allocation; it bounds every offset
 * this function returns so a malformed doorbell cannot produce a read outside
 * the buffer.  Rejects:
 *   - a doorbell whose derived total is not strictly larger than bufsz;
 *   - (total - bufsz) not divisible by 3 (the three header blocks);
 *   - a block_size that could not hold the u32 pointers it must hold;
 *   - a bufsz that is not a whole number of blocks -- the rptr/wptr advance
 *     is align_up(..., block_size) % buf_size, so a non-multiple would let a
 *     pointer land mid-block and desynchronise both sides;
 *   - offset + total running past the shared buffer.
 */
int ntasi_aop_afk_ring_parse(uint64_t initrb_msg, uint32_t bufsz, uint32_t shared_size,
                             struct ntasi_aop_afk_ring *out);

uint32_t ntasi_aop_afk_ring_bufsz_offset(const struct ntasi_aop_afk_ring *ring);
uint32_t ntasi_aop_afk_ring_rptr_offset(const struct ntasi_aop_afk_ring *ring);
uint32_t ntasi_aop_afk_ring_wptr_offset(const struct ntasi_aop_afk_ring *ring);
uint32_t ntasi_aop_afk_ring_data_offset(const struct ntasi_aop_afk_ring *ring);

/* -- receive side -------------------------------------------------------- */

/*
 * True when an entry of `qe_size` payload bytes cannot start at `rptr`, so the
 * producer restarted it at offset 0 (aop.rs:361-376).  The caller must re-read
 * the queue-entry header from offset 0 when this returns true.
 */
bool ntasi_aop_afk_rx_rewinds(const struct ntasi_aop_afk_ring *ring, uint32_t rptr,
                              uint32_t qe_size);

/*
 * Advance rptr past an entry: align_up(rptr + 16 + qe_size, block_size) %
 * buf_size (aop.rs:382).  Returns ERR_MALFORMED if the entry does not fit the
 * ring at all, which is a corrupt producer rather than a wrap.
 */
int ntasi_aop_afk_rx_advance(const struct ntasi_aop_afk_ring *ring, uint32_t rptr,
                             uint32_t qe_size, uint32_t *out_rptr);

/* -- transmit side ------------------------------------------------------- */

struct ntasi_aop_afk_tx_plan {
    uint32_t entry_offset;   /* where the 16-byte QE header goes (from data base) */
    uint32_t payload_offset; /* entry_offset + 16                                 */
    uint32_t next_wptr;
    bool     rewound;
};

/*
 * Where to place an entry with `payload_len` bytes of payload, given the
 * current pointers (aop.rs:500-530).  Returns ERR_CAPACITY when the ring is
 * full by the producer's own test (wptr < rptr && wptr + 16 >= rptr) or when
 * the entry could never fit the ring.
 */
int ntasi_aop_afk_tx_plan(const struct ntasi_aop_afk_ring *ring, uint32_t rptr,
                          uint32_t wptr, uint32_t payload_len,
                          struct ntasi_aop_afk_tx_plan *out);

/* -- queue-entry header -------------------------------------------------- */

int ntasi_aop_afk_qe_pack(uint32_t channel, uint32_t type, uint32_t size, uint8_t *out,
                          size_t capacity);
int ntasi_aop_afk_qe_parse(const uint8_t *in, size_t length, uint32_t *out_size,
                           uint32_t *out_channel, uint32_t *out_type);

/* -- endpoint handshake state machine ------------------------------------ */

enum ntasi_aop_afk_ep_state {
    NTASI_AOP_EP_STOPPED = 0,
    NTASI_AOP_EP_INIT_SENT,   /* we sent INIT, waiting for the peer's INIT     */
    NTASI_AOP_EP_BUF_WANTED,  /* peer asked for a buffer, we must ACK a DVA    */
    NTASI_AOP_EP_RINGS,       /* buffer acked, collecting INIT_TX / INIT_RX    */
    NTASI_AOP_EP_STARTED,     /* both rings present, START sent                */
    NTASI_AOP_EP_RUNNING,     /* START_ACK seen                                */
    NTASI_AOP_EP_STOPPING,    /* SHUTDOWN sent                                 */
    NTASI_AOP_EP_FAILED,
};

enum ntasi_aop_afk_action {
    NTASI_AOP_ACT_NONE = 0,
    NTASI_AOP_ACT_SEND_INIT_ACK,
    NTASI_AOP_ACT_ALLOC_BUFFER, /* param = required byte size */
    NTASI_AOP_ACT_SET_RX,       /* param = the raw doorbell   */
    NTASI_AOP_ACT_SET_TX,       /* param = the raw doorbell   */
    NTASI_AOP_ACT_SEND_START,
    NTASI_AOP_ACT_DRAIN_RX,
    NTASI_AOP_ACT_SHUTDOWN_DONE,
};

struct ntasi_aop_afk_endpoint {
    uint8_t                     index;   /* RTKit endpoint number (0x20..0x2e) */
    enum ntasi_aop_afk_ep_state state;
    bool                        have_rx;
    bool                        have_tx;
    uint16_t                    seq;
    struct ntasi_aop_afk_ring   rx;
    struct ntasi_aop_afk_ring   tx;
};

struct ntasi_aop_afk_event {
    enum ntasi_aop_afk_action action;
    uint64_t                  param;
};

void ntasi_aop_afk_endpoint_init(struct ntasi_aop_afk_endpoint *ep, uint8_t index);

/*
 * Feed one inbound doorbell.  Returns NTASI_AOP_OK and fills `out` with the
 * action the transport owes the coprocessor, or an error for a message that is
 * illegal in the current state (a duplicate GETBUF, a second INIT_RX, a
 * doorbell for an endpoint that was never started).  Fail-closed: an unknown
 * opcode is an error, not a shrug, because a silently ignored doorbell shows
 * up later as a hung handshake with no evidence.
 */
int ntasi_aop_afk_endpoint_recv(struct ntasi_aop_afk_endpoint *ep, uint64_t msg,
                                struct ntasi_aop_afk_event *out);

/* Record the rings once the caller has resolved the doorbell against bufsz. */
int ntasi_aop_afk_endpoint_set_ring(struct ntasi_aop_afk_endpoint *ep, bool is_rx,
                                    const struct ntasi_aop_afk_ring *ring,
                                    struct ntasi_aop_afk_event *out);

/* -- in-flight EPIC call table ------------------------------------------- */

/*
 * aop.rs sizes this at AOP_MAX_CALLS = 8 (aop.rs:29) and uses tag = index + 1
 * so that tag 0 can mean "none".
 *
 * NOTE: aop.rs:438 tests `tag - 1 > self.calls.len()`, which admits
 * tag == len + 1 and indexes one past the array.  This implementation uses
 * `>=` and rejects it, deliberately diverging from upstream.
 */
#define NTASI_AOP_MAX_CALLS 8u

struct ntasi_aop_call_slot {
    bool     in_use;
    bool     complete;
    uint16_t subtype;
    uint32_t retcode;
};

struct ntasi_aop_call_table {
    struct ntasi_aop_call_slot slots[NTASI_AOP_MAX_CALLS];
};

void ntasi_aop_call_table_init(struct ntasi_aop_call_table *table);

/* Reserve the lowest free tag.  Returns ERR_CAPACITY when all 8 are busy. */
int ntasi_aop_call_alloc(struct ntasi_aop_call_table *table, uint16_t subtype,
                         uint16_t *out_tag);

/* Record a reply.  Rejects a tag that is out of range or not in flight. */
int ntasi_aop_call_complete(struct ntasi_aop_call_table *table, uint16_t tag,
                            uint32_t retcode);

/* Collect a completed reply and free the slot. */
int ntasi_aop_call_take(struct ntasi_aop_call_table *table, uint16_t tag,
                        uint32_t *out_retcode);

/* Abandon an in-flight call (timeout, endpoint reset). */
int ntasi_aop_call_release(struct ntasi_aop_call_table *table, uint16_t tag);

#endif /* NTASI_APPLE_AOP_AFK_CORE_H */
