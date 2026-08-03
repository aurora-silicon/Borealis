/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_DCPEP_H
#define ASI_APPLE_DCP_DCPEP_H

/*
 * Classic Apple DCP "dcpep" full-RPC endpoint, host-testable codec.
 *
 * dcpep is RTKit application endpoint 0x37 (proxyclient/m1n1/fw/dcp/client.py:11
 * `0x37: DCPEndpoint`). Unlike the AFK/EPIC endpoints (0x20-0x2f, modeled in
 * src/apple-afk-core) and the "iboot" swap interface built on top of AFK
 * (endpoint 0x23, src/apple-dcp-iboot-core), dcpep has **no C implementation
 * in m1n1** -- it exists only in the MIT-licensed Python proxyclient tooling
 * (repos/m1n1/proxyclient/m1n1/fw/dcp/dcpep.py, ipc.py, manager.py, client.py).
 * This module is a byte-exact port of dcpep.py's wire encoding, pinned
 * against drivers/AppleDcp/README.md SS2.6 and SS5.4 (worked test vectors).
 * All source citations below are `dcpep.py:NN` unless another file is named.
 *
 * ---- Two message layers ----
 *
 *  1. A 64-bit RTKit doorbell payload (the same "one message = 64-bit
 *     payload + endpoint byte" RTKit model every other endpoint uses,
 *     src/apple-rtkit-core), with a 4-bit TYPE field in bits[3:0]
 *     (`class DCPMessage(Register64): TYPE = 3, 0`, dcpep.py:11-12) selecting
 *     one of three sub-formats: SetShmem (TYPE=0, sent once at init to hand
 *     DCP the shared-memory region's DVA), InitComplete (TYPE=1, DCP->AP),
 *     and Msg (TYPE=2, every call/callback/ack after that).
 *  2. Inside the shared-memory region the SetShmem message points at
 *     (0x100000 bytes, dcpep.py:162), six fixed-offset, fixed-size (0x8000
 *     byte) channels (dcpep.py:126-131). A Msg's OFF/LEN fields address a
 *     byte range *within* whichever channel its CTX field selects
 *     (`CallContext`, dcpep.py:22-28). At that byte range sits a 12-byte call
 *     header -- `tag[4] (byte-reversed ASCII) | in_len u32 LE | out_len u32
 *     LE`, dcpep.py:64 -- followed immediately by `in_len` bytes of input
 *     argument data. `out_len` bytes are *reserved* right after the input
 *     (not written by the caller) for the callee to fill in later at the
 *     same offset (dcpep.py:65,71,105).
 *
 * ---- Inline arguments, not OOL (contrast with AFK/EPIC) ----
 *
 * AFK/EPIC commands (src/apple-afk-core's `ntasi_epic_cmd_pack`) never
 * inline their arguments: the 70-byte QE payload is a fixed-size descriptor
 * of {rxbuf DVA, txbuf DVA, rxlen, txlen} pointing at two pre-mapped,
 * per-endpoint DMA buffers reused across every command (afk.c:75-83,
 * 517-520) -- this is out-of-line (OOL) argument passing. Classic dcpep is
 * the opposite: there is no separate argument buffer or DVA descriptor at
 * all. The call header and the input bytes are written directly into the
 * fixed shared-memory call channel at a computed offset (dcpep.py:62-68,
 * `writemem(shmem + buf + off, data)`), and the reply bytes are written back
 * in place at `off + 12 + in_len` in that same channel (dcpep.py:83,
 * 109-110). `asi_dcpep_call_pack` reflects this directly: it takes the
 * argument bytes themselves (not a DVA), matching the wire format's
 * inline-only design.
 *
 * ---- What this module models beyond generic framing ----
 *
 * Most per-method argument/return *payload* structs remain firmware-version-
 * fluid -- `ipc.py` gates dozens of them on `Ver.check(...)` (V13_5 in
 * particular reshapes many calls). The J414s path is the deliberate
 * exception: the fixed macOS 13.5 A407/A408 swap-start/swap-submit payloads
 * below are ported from m1n1's V13.5 field order because they are required by
 * Asahi's 120 Hz timestamp workaround. Other method payloads remain outside
 * this codec's scope.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Endpoint constant ---- */

#define ASI_DCPEP_ENDPOINT 0x37u /* client.py:11 */

/* ---- GENMASK helper (mirrors apple-afk-core's, kept local: this module has
 * no dependency on src/apple-afk-core, matching apple-dcp-iboot-core's
 * precedent of standing alone). ---- */
#define ASI_DCPEP_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & (((uint64_t)~0ull) >> (63 - (h))))

/* ---- Message TYPE field, bits[3:0] (dcpep.py:11-12) ---- */

#define ASI_DCPEP_TYPE_MASK ASI_DCPEP_GENMASK(3, 0)

enum asi_dcpep_msg_type {
    ASI_DCPEP_TYPE_SET_SHMEM = 0,     /* dcpep.py:14-17 */
    ASI_DCPEP_TYPE_INIT_COMPLETE = 1, /* dcpep.py:19-20 */
    ASI_DCPEP_TYPE_MSG = 2,           /* dcpep.py:30-35 */
};

/* ---- SetShmem fields (TYPE=0, dcpep.py:14-17) ---- */

#define ASI_DCPEP_SETSHMEM_DVA_MASK ASI_DCPEP_GENMASK(63, 16)
#define ASI_DCPEP_SETSHMEM_DVA_SHIFT 16u
#define ASI_DCPEP_SETSHMEM_FLAG_MASK ASI_DCPEP_GENMASK(7, 4)
#define ASI_DCPEP_SETSHMEM_FLAG_SHIFT 4u

/* ---- Msg fields (TYPE=2, dcpep.py:30-35) ---- */

#define ASI_DCPEP_MSG_LEN_MASK ASI_DCPEP_GENMASK(63, 32)
#define ASI_DCPEP_MSG_LEN_SHIFT 32u
#define ASI_DCPEP_MSG_OFF_MASK ASI_DCPEP_GENMASK(31, 16)
#define ASI_DCPEP_MSG_OFF_SHIFT 16u
#define ASI_DCPEP_MSG_CTX_MASK ASI_DCPEP_GENMASK(11, 8)
#define ASI_DCPEP_MSG_CTX_SHIFT 8u
#define ASI_DCPEP_MSG_ACK_BIT 6u /* dcpep.py:34 */

/* ---- CallContext, the Msg.CTX enum (dcpep.py:22-28). Values 1 and 5 are
 * intentionally unused gaps in the source enum -- not a typo here. ---- */
enum asi_dcpep_ctx {
    ASI_DCPEP_CTX_CB = 0,
    ASI_DCPEP_CTX_CMD = 2,
    ASI_DCPEP_CTX_ASYNC = 3,
    ASI_DCPEP_CTX_OOBCB = 4,
    ASI_DCPEP_CTX_OOBCMD = 6,
    ASI_DCPEP_CTX_OOBASYNC = 7,
};

/* ---- Shared-memory region and channel geometry (dcpep.py:126-131, 162) ---- */

#define ASI_DCPEP_SHMEM_SIZE 0x100000u  /* ioalloc'd once at init, dcpep.py:162 */
#define ASI_DCPEP_CHANNEL_SIZE 0x8000u  /* every channel is this size */

#define ASI_DCPEP_CH_CMD_BASE 0x00000u
#define ASI_DCPEP_CH_OOBCMD_BASE 0x08000u
#define ASI_DCPEP_CH_ASYNC_BASE 0x40000u
#define ASI_DCPEP_CH_OOBASYNC_BASE 0x48000u
#define ASI_DCPEP_CH_CB_BASE 0x60000u
#define ASI_DCPEP_CH_OOBCB_BASE 0x68000u

/* ---- 12-byte call/callback header (dcpep.py:64, 101) ---- */

#define ASI_DCPEP_CALL_HDR_SIZE 12u
#define ASI_DCPEP_STRIDE_ALIGN 0x40u /* align_up(data_size, 0x40), dcpep.py:73 */

/*
 * PACKING PORTABILITY -- read before moving any struct across this line.
 *
 * asi_dcpep_call_hdr below is a dcpep wire-ABI layout and must be
 * byte-exact. GCC/Clang express that with `__attribute__((packed))`; MSVC's
 * cl.exe cannot parse that syntax at all (it previously blocked the entire
 * `gpu/agxkmd` Windows kernel driver build the same way -- see
 * src/agx-initdata-core/agx_initdata.h for that precedent and the fix this
 * mirrors), which matters here because a Windows DCP display driver built
 * with cl.exe would include this header.
 *
 * So: the attribute becomes ASI_DCPEP_PACKED (empty under MSVC), and MSVC
 * instead gets a `#pragma pack(push, 1)` region covering the struct.
 *
 * WHY A REGION AND NOT THE WHOLE FILE: this header also contains
 * `struct asi_dcpep_method` (further down, the pinned-method lookup table
 * entry), which is deliberately NOT packed -- it holds a `const char *name`
 * pointer and a `bool`, not wire bytes. Checked with
 * `grep -n "^struct \|ASI_DCPEP_PACKED\|^};" apple_dcp_dcpep.h`:
 * asi_dcpep_call_hdr is the ONLY PACKED struct in this file, so the region
 * below scopes to exactly that one struct rather than spanning to
 * asi_dcpep_method.
 *
 * This is verified, not asserted: the struct in the region carries a
 * `_Static_assert(sizeof(...) == N)` and per-field `offsetof` checks below,
 * so if MSVC's packing ever disagreed with the GCC/Clang layout the build
 * would fail rather than emit a driver with a silently wrong dcpep header.
 */
#if defined(_MSC_VER)
#  define ASI_DCPEP_PACKED
#  pragma pack(push, 1)
#else
#  define ASI_DCPEP_PACKED __attribute__((packed))
#endif

/* Wire layout of the 12-byte call header. Exists so its sizeof()/offsetof()
 * can be _Static_assert'd against dcpep.py's `struct.pack("<II", in_len,
 * out_len)` layout at compile time (mirrors apple_afk.h/apple_dcp_iboot.h's
 * approach); the pack/parse functions below still marshal explicit
 * little-endian bytes rather than relying on memcpy of this struct, so
 * output does not depend on host endianness or struct-layout ABI. */
struct asi_dcpep_call_hdr {
    uint8_t tag[4];    /* ASCII tag, byte-reversed on the wire */
    uint32_t in_len;
    uint32_t out_len;
} ASI_DCPEP_PACKED;

_Static_assert(sizeof(struct asi_dcpep_call_hdr) == ASI_DCPEP_CALL_HDR_SIZE,
               "dcpep call header size 12 (dcpep.py:64)");
_Static_assert(offsetof(struct asi_dcpep_call_hdr, tag) == 0, "call_hdr.tag offset");
_Static_assert(offsetof(struct asi_dcpep_call_hdr, in_len) == 4, "call_hdr.in_len offset");
_Static_assert(offsetof(struct asi_dcpep_call_hdr, out_len) == 8, "call_hdr.out_len offset");

/* ASI_DCPEP_PACK_POP -- end of the byte-exact wire-ABI region opened
 * above. asi_dcpep_method (below, a name/pointer lookup-table entry) is NOT
 * packed and must stay outside the pragma region. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* ---- Status codes ---- */

enum asi_dcpep_status {
    ASI_DCPEP_OK = 0,
    ASI_DCPEP_ERR_ARGUMENT = -1,  /* NULL pointer, or a malformed tag/ctx value */
    ASI_DCPEP_ERR_RANGE = -2,     /* offset/length outside the supplied buffer */
    ASI_DCPEP_ERR_TYPE = -3,      /* wrong Msg TYPE, or a ctx/ack combo the Rx
                                      * dispatcher (dcpep.py:133-153) rejects */
    ASI_DCPEP_ERR_NOT_FOUND = -4, /* tag not in asi_dcpep_pinned_methods */
};

/* ---- Message word pack/parse (64-bit RTKit payload, endpoint 0x37) ---- */

/* TYPE field, bits[3:0]. Always defined for any 64-bit value. */
uint8_t asi_dcpep_msg_type(uint64_t msg);

/* AP->DCP once at init: SetShmem(DVA=dva, FLAG=0) -- FLAG is a real wire
 * field (dcpep.py:16) but is never set to anything but its zero default
 * anywhere in the source tree; asi_dcpep_msg_set_shmem_parse below still
 * decodes it in case a future capture shows otherwise. */
uint64_t asi_dcpep_msg_set_shmem(uint64_t dva);

/* Parse a SetShmem message. Rejects (ASI_DCPEP_ERR_TYPE) anything whose
 * TYPE isn't ASI_DCPEP_TYPE_SET_SHMEM. */
int asi_dcpep_msg_set_shmem_parse(uint64_t msg, uint64_t *dva, uint8_t *flag);

/* DCP->AP: InitComplete, no payload fields (dcpep.py:19-20, 165-166). */
uint64_t asi_dcpep_msg_init_complete(void);
bool asi_dcpep_msg_is_init_complete(uint64_t msg);

/* Pack/parse a Msg word (dcpep.py:30-35). `ctx` is an asi_dcpep_ctx value
 * (or any 4-bit value on the wire -- asi_dcpep_msg does not itself
 * validate `ctx` against the enum, matching that CTX is an unconstrained
 * bitfield on the wire; validate separately with asi_dcpep_rx_classify if
 * the value came from an untrusted peer). */
uint64_t asi_dcpep_msg(uint8_t ctx, bool ack, uint16_t off, uint32_t len);

/* Rejects (ASI_DCPEP_ERR_TYPE) anything whose TYPE isn't
 * ASI_DCPEP_TYPE_MSG. */
int asi_dcpep_msg_parse(uint64_t msg, uint8_t *ctx, bool *ack, uint16_t *off, uint32_t *len);

/* ---- Channel geometry / index math ---- */

/* Base offset + size (always ASI_DCPEP_CHANNEL_SIZE) of the channel a
 * given CallContext names for the AP's *own* traffic on that context (i.e.
 * the DCPCallChannel/DCPCallbackChannel each CallContext value was
 * constructed with, dcpep.py:126-131). NOTE: this is NOT always the buffer
 * to read from when classifying an *inbound* message -- see
 * asi_dcpep_route_channel_base and the OOBCMD/OOBCB gotcha documented
 * there. Rejects (ASI_DCPEP_ERR_ARGUMENT) any ctx with no channel (the
 * gaps at 1 and 5, or ctx > 7). */
int asi_dcpep_channel_base(uint8_t ctx, uint32_t *base, uint32_t *size);

/* shmem_dva + channel_base(ctx) + off. Returns ASI_DCPEP_ERR_ARGUMENT for
 * an invalid ctx (see asi_dcpep_channel_base); does not itself bounds-check
 * off against the channel size (use asi_dcpep_channel_offset_valid). */
int asi_dcpep_channel_addr(uint64_t shmem_dva, uint8_t ctx, uint32_t off, uint64_t *addr);

/* off + data_size <= ASI_DCPEP_CHANNEL_SIZE (dcpep.py:66's
 * `assert (self.off + data_size) <= self.bufsize`). Overflow-safe. */
bool asi_dcpep_channel_offset_valid(uint32_t off, uint32_t data_size);

/* ---- Rx dispatch classification (mirrors DCPEndpoint.Rx, dcpep.py:133-153) ----
 *
 * dcpep's incoming-message routing is NOT a simple "ctx selects one of six
 * channels" table: an ACK (completion notice) for an AP-initiated CMD call
 * arrives with CTX equal to *either* CMD or CB; an ACK for OOBCMD arrives
 * with CTX equal to *either* OOBCMD or OOBCB; and, most surprisingly, a
 * brand-new unsolicited callback signalled with CTX==OOBCMD (ACK=0) is read
 * from the **OOBCB** channel buffer (0x68000), not the OOBCMD buffer
 * (0x8000) that ctx value's own channel_base would suggest (dcpep.py:145-146
 * `elif msg.CTX == CallContext.OOBCMD: self.ch_oobcb.cb(msg)` -- `ch_oobcb`
 * is the DCPCallbackChannel built with buf=0x68000, dcpep.py:130). This is
 * reproduced exactly, not simplified or "corrected".
 */
enum asi_dcpep_rx_route {
    ASI_DCPEP_RX_ACK_CMD,    /* ack for the AP's own CMD call (ctx CMD or CB, ack=1) */
    ASI_DCPEP_RX_ACK_OOBCMD, /* ack for the AP's own OOBCMD call (ctx OOBCMD or OOBCB, ack=1) */
    ASI_DCPEP_RX_CB,         /* new callback, read from the CB channel (ctx CB, ack=0) */
    ASI_DCPEP_RX_OOBCB,      /* new callback, read from the OOBCB channel (ctx OOBCMD, ack=0) */
    ASI_DCPEP_RX_ASYNC,      /* new callback, read from the ASYNC channel (ctx ASYNC, ack=0) */
    ASI_DCPEP_RX_OOBASYNC,   /* new callback, read from the OOBASYNC channel (ctx OOBASYNC, ack=0) */
};

/* Classify an incoming Msg's (ctx, ack) pair. Rejects (ASI_DCPEP_ERR_TYPE)
 * any combination outside the table above (dcpep.py:141, 152 `raise
 * Exception(f"Unknown RX ... channel {msg.CTX}")`). */
int asi_dcpep_rx_classify(uint8_t ctx, bool ack, enum asi_dcpep_rx_route *route);

/* The channel buffer base a given route actually reads from -- see the
 * OOBCMD/OOBCB note above. Only defined for the four non-ACK routes (a
 * completion ACK touches no channel buffer, it only flips a pending-call
 * flag: dcpep.py:56-60); returns ASI_DCPEP_ERR_ARGUMENT for
 * ASI_DCPEP_RX_ACK_CMD/ASI_DCPEP_RX_ACK_OOBCMD. */
int asi_dcpep_route_channel_base(enum asi_dcpep_rx_route route, uint32_t *base, uint32_t *size);

/* ---- Tag encode/decode (the A###/D### method-tag namespace) ---- */

/* Reverse a 4-byte ASCII tag ("A000" -> bytes 30 30 30 41), matching
 * `tag.encode("ascii")[::-1]` (dcpep.py:64). */
void asi_dcpep_tag_encode(const char tag[4], uint8_t out[4]);

/* Inverse of asi_dcpep_tag_encode, matching `data[:4][::-1].decode("ascii")`
 * (dcpep.py:100). tag_out is NOT NUL-terminated (exactly 4 bytes written). */
void asi_dcpep_tag_decode(const uint8_t in[4], char tag_out[4]);

/* AP->DCP call vs DCP->AP callback, by convention the first tag character
 * ('A'/'D'). manager.py's dispatcher uses exactly this test to reject
 * callback tags from the AP-call name lookup (manager.py:53
 * `tag.startswith("D")`). */
bool asi_dcpep_tag_is_call(const char tag[4]);
bool asi_dcpep_tag_is_callback(const char tag[4]);

/* Parse/format the "A###"/"D###" convention (kind = 'A' or 'D', num =
 * 0..999) every tag in ipc.py follows (e.g. A000, A407, D208). This is a
 * *naming* convention observed in ipc.py's method tables, not a constraint
 * dcpep.py's wire format itself enforces -- dcpep.py treats a tag as an
 * arbitrary 4-byte ASCII string (dcpep.py:64, 100). Rejects
 * (ASI_DCPEP_ERR_ARGUMENT) a tag/kind/num outside that convention. */
int asi_dcpep_tag_parse_num(const char tag[4], char *kind, uint16_t *num);
int asi_dcpep_tag_format(char kind, uint16_t num, char tag_out[4]);

/* ---- 12-byte call header pack/parse ---- */

int asi_dcpep_call_hdr_pack(const char tag[4], uint32_t in_len, uint32_t out_len,
                               uint8_t out[ASI_DCPEP_CALL_HDR_SIZE]);
int asi_dcpep_call_hdr_parse(const uint8_t in[ASI_DCPEP_CALL_HDR_SIZE], char tag_out[4],
                                uint32_t *in_len, uint32_t *out_len);

/* 12 + in_len + out_len (dcpep.py:65) -- the value carried in a Msg's LEN
 * field for this call, NOT the number of bytes actually written to shared
 * memory (the trailing out_len region is reserved, not written). */
uint32_t asi_dcpep_call_data_size(uint32_t in_len, uint32_t out_len);

/* align_up(asi_dcpep_call_data_size(in_len, out_len), 0x40) (dcpep.py:73)
 * -- how far a channel's stacking `off` cursor advances past this call. */
uint32_t asi_dcpep_call_stride(uint32_t in_len, uint32_t out_len);

/* off + 12 + in_len (dcpep.py:71 for an AP-initiated call, dcpep.py:105 for
 * an inbound DCP callback) -- where the out_len-byte reply/output lands. */
uint32_t asi_dcpep_call_out_off(uint32_t off, uint32_t in_len);

/*
 * Pack an AP->DCP call's on-wire bytes: the 12-byte header followed by
 * `in_len` bytes copied from `in` (mirrors dcpep.py:62-68's `data = tag[::-1]
 * + pack("<II", in_len, out_len) + inbuf`; `writemem` then writes exactly
 * those `12 + in_len` bytes -- the `out_len` reservation is not written).
 * Writes `12 + in_len` bytes to `out` (out_cap must be at least that) and
 * sets `*data_size` to `asi_dcpep_call_data_size(in_len, out_len)` -- the
 * value to put in the Msg word's LEN field and to feed to
 * asi_dcpep_call_stride. Rejects (ASI_DCPEP_ERR_ARGUMENT) NULL
 * tag/out/data_size, or NULL `in` with in_len > 0; rejects
 * (ASI_DCPEP_ERR_RANGE) out_cap too small.
 */
int asi_dcpep_call_pack(const char tag[4], const void *in, uint32_t in_len, uint32_t out_len,
                           uint8_t *out, size_t out_cap, uint32_t *data_size);

/*
 * Parse an inbound DCP->AP callback's header + locate its input/output byte
 * ranges (mirrors dcpep.py:98-105's `cb()`). `chan_buf`/`chan_buf_len` is the
 * callback channel's own buffer (index 0 == that channel's base, i.e. already
 * relative to whichever base asi_dcpep_route_channel_base returned);
 * `off`/`len` are the incoming Msg word's OFF/LEN fields. Unlike dcpep.py
 * (which silently truncates via Python slicing if `len` undershoots
 * `12 + in_len`), this rejects (ASI_DCPEP_ERR_RANGE) that case explicitly,
 * and rejects `off + len` overrunning `chan_buf_len`. `*in_data_off` is the
 * byte offset (within chan_buf) of the `in_len` input bytes;
 * `*out_off = asi_dcpep_call_out_off(off, *in_len)` is where the reply
 * must be written.
 */
int asi_dcpep_cb_parse(const uint8_t *chan_buf, size_t chan_buf_len, uint32_t off, uint32_t len,
                          char tag_out[4], uint32_t *in_len, uint32_t *out_len, size_t *in_data_off,
                          uint32_t *out_off);

/* ---- J414s / macOS 13.5 A408 swap payload ----
 *
 * Asahi's 120 Hz workaround is not an iBoot timing flag.  On J414s the DCP
 * accepts the 120 Hz timing only when the three timestamp fields in the
 * dcpep A408 `swap_submit_dcp` record are non-zero.  m1n1's V13_5 IPC layout
 * is used here because the target M2 Pro firmware is in that layout family.
 * The payload is kept separate from the framing functions above so a future
 * firmware revision can add a new versioned packer without changing the
 * endpoint ABI.
 */
#define ASI_DCPEP_SWAP_SURFACE_COUNT 4u
#define ASI_DCPEP_SWAP_SURFACE2_COUNT 5u
#define ASI_DCPEP_SWAP_REC_V13_5_SIZE 0x468u
#define ASI_DCPEP_IOSURFACE_V13_5_SIZE 0x88u
#define ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE 24u
#define ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE 24u
#define ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE 0x9C0u
#define ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE 12u
#define ASI_DCPEP_SWAP_TS1_OFFSET 0x00u
#define ASI_DCPEP_SWAP_TS2_OFFSET 0x08u
#define ASI_DCPEP_SWAP_TS3_OFFSET 0x30u

struct asi_dcpep_swap_submit_v13_5 {
    uint32_t swap_id;
    uint32_t surface_id;
    uint64_t surface_iova;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    bool use_timestamps;
    uint64_t timestamp;
};

/* A407's inline InOutPtr(uint) + InOutPtr(IOUserClient) payload. */
int asi_dcpep_swap_start_v13_5_pack(
    uint32_t requested_swap_id,
    uint8_t out[ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE]);
int asi_dcpep_swap_start_v13_5_response_parse(
    const uint8_t *response, size_t response_size, uint32_t *swap_id,
    uint32_t *ret);

/* True only for the native J414s geometry and a requested 120 Hz-or-higher
 * mode.  This is the policy gate used by Display before setting A408 fields. */
bool asi_dcpep_j414s_uses_timestamps(uint32_t width, uint32_t height,
                                       uint32_t refresh_hz);

/* Set ts1, ts2 and ts3 in an already-built V13_5 swap record.  The values are
 * intentionally opaque to DCP; Asahi observed that any non-zero value works.
 */
int asi_dcpep_swap_rec_set_timestamps(
    uint8_t swap_record[ASI_DCPEP_SWAP_REC_V13_5_SIZE], uint64_t timestamp);

/* Pack the V13_5 A408 method input (not the 12-byte dcpep call header).
 * The output is exactly ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE bytes and
 * the corresponding A408 call reserves the fixed 12-byte response above. */
int asi_dcpep_swap_submit_v13_5_pack(
    const struct asi_dcpep_swap_submit_v13_5 *config,
    uint8_t out[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE]);

/* Decode the V13_5 A408 output: bool, opaque uint32, and return status. */
int asi_dcpep_swap_submit_v13_5_response_parse(
    const uint8_t *response, size_t response_size, uint8_t *out_bool,
    uint32_t *opaque_out, uint32_t *ret);

/* ---- Pinned methods ----
 *
 * The only per-method facts drivers/AppleDcp/README.md pins with a source
 * citation (SS2.6): these four tags exist, their direction (A=call/
 * D=callback), and their name. The J414s V13.5 A407/A408 payloads are modeled
 * above; the remaining method payloads are explicitly out of scope -- see
 * the header comment and README.md "UNKNOWN".
 */
struct asi_dcpep_method {
    const char tag[5]; /* NUL-terminated for convenience */
    const char *name;
    bool is_call; /* true: A### (AP->DCP); false: D### (DCP->AP) */
};

#define ASI_DCPEP_PINNED_METHODS_COUNT 4u
extern const struct asi_dcpep_method asi_dcpep_pinned_methods[ASI_DCPEP_PINNED_METHODS_COUNT];

/* Linear lookup by tag. Returns ASI_DCPEP_ERR_NOT_FOUND if `tag` isn't one
 * of asi_dcpep_pinned_methods. */
int asi_dcpep_lookup_pinned(const char tag[4], const struct asi_dcpep_method **out);

#endif
