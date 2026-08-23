/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Guest-side core of m1n1's hv_xfer bulk host<->guest channel.
 *
 * WHAT THE CHANNEL IS.  m1n1's vUART is a trapping stage-2 hook, so every
 * byte the guest reads or writes is a VM exit -- measured at ~94 us/byte on
 * J414s, i.e. 2.6-5.0 KB/s, and independent of baud.  hv_xfer instead maps a
 * window of ordinary DRAM into the guest as a NORMAL stage-2 mapping (guest
 * loads/stores never trap) plus one hooked 16 KiB doorbell page.  The guest
 * writes a command word to the doorbell; that single trap parks the vCPU in
 * hv_exc_proxy() while the tethered Mac moves the whole window in one
 * REQ_MEMWRITE/REQ_MEMREAD, then the guest resumes.  One exit per window
 * instead of one per byte.  Measured on this hardware, three consecutive
 * runs: 10.6 MB/s write, 23.3 MB/s read.
 *
 * WHY THIS FILE IS FREESTANDING.  Everything here is pure byte and register
 * arithmetic over a two-function MMIO vtable, with no WDK dependency, so the
 * whole command sequencer is exercised on the host by
 * tests/AppleHvXferCoreTests.c against a simulator that mirrors m1n1's
 * src/hv_xfer.c register semantics exactly.  The KMDF half (AppleHvXfer.c)
 * only supplies MmMapIoSpaceEx/READ_REGISTER_ULONG and the buffers.
 *
 * THE ONE RULE THAT MATTERS MOST.  m1n1's handle_xfer() returns false for any
 * register access that is not 4 or 8 bytes wide, or that is unaligned, or
 * that runs off the end of NAME.  A hook returning false makes hv_emulate_rw()
 * fail, which makes hv_handle_dabort() fail, which drops the guest into
 * hv_exc_proxy(EXC_SYNC) -- the vCPU parks in the hypervisor shell and the
 * machine needs operator intervention.  So this code issues 32-bit accesses
 * and nothing else, ever, including into NAME.  The host tests assert that
 * property by recording the width of every access the sequencer makes.
 *
 * ABI SOURCE OF TRUTH: the sibling m1n1 fork's src/hv_xfer.h. The offsets,
 * commands and statuses below are a copy; tests/AppleHvXferCoreTests.c
 * re-derives them from that header when it is present, and
 * tests/test_hvxfer_abi_parity.py fails the build if the two ever drift.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- doorbell register file (mirrors HV_XFER_REG_*) ---------------------- */

#define APPLE_HVXFER_REG_ID        0x000u /* RO 'HVXF' */
#define APPLE_HVXFER_REG_VERSION   0x004u /* RO protocol version */
#define APPLE_HVXFER_REG_FEATURES  0x008u /* RO APPLE_HVXFER_FEAT_* */
#define APPLE_HVXFER_REG_PAGESIZE  0x00cu /* RO window alignment granule */
#define APPLE_HVXFER_REG_WIN_LO    0x010u /* RO active window base, low */
#define APPLE_HVXFER_REG_WIN_HI    0x014u /* RO active window base, high */
#define APPLE_HVXFER_REG_WIN_SIZE  0x018u /* RO active window size */
#define APPLE_HVXFER_REG_MAX_XFER  0x01cu /* RO largest LEN a command accepts */
#define APPLE_HVXFER_REG_CMD       0x020u /* WO write executes */
#define APPLE_HVXFER_REG_OFF       0x024u /* RW byte offset into the window */
#define APPLE_HVXFER_REG_LEN       0x028u /* RW byte count */
#define APPLE_HVXFER_REG_TAG       0x02cu /* RW stream id; bit31 = guest->host */
#define APPLE_HVXFER_REG_STATUS    0x030u /* RO s32 result of the last command */
#define APPLE_HVXFER_REG_RESULT    0x034u /* RO bytes actually moved */
#define APPLE_HVXFER_REG_SEQ       0x038u /* RO completed-command counter */
#define APPLE_HVXFER_REG_ERRORS    0x03cu /* RO failed-command counter */
#define APPLE_HVXFER_REG_UWIN_LO   0x040u /* RW guest-supplied window, low */
#define APPLE_HVXFER_REG_UWIN_HI   0x044u /* RW guest-supplied window, high */
#define APPLE_HVXFER_REG_UWIN_SIZE 0x048u /* RW guest-supplied window size */
#define APPLE_HVXFER_REG_NAME      0x080u /* RW 64-byte NUL-padded ASCII name */

#define APPLE_HVXFER_ID        0x46585648u /* 'HVXF' little-endian */
#define APPLE_HVXFER_VERSION   1u
#define APPLE_HVXFER_NAME_SIZE 64u
#define APPLE_HVXFER_PAGE_SIZE 0x4000u /* EL2's stage-2 granule, not Windows' */
#define APPLE_HVXFER_REGS_SIZE 0x4000u

#define APPLE_HVXFER_FEAT_HOST       0x1u /* a host engine answered at least once */
#define APPLE_HVXFER_FEAT_SET_WINDOW 0x2u /* SET_WINDOW/RESET_WINDOW implemented */

#define APPLE_HVXFER_CMD_NOP          0u
#define APPLE_HVXFER_CMD_PING         1u
#define APPLE_HVXFER_CMD_OPEN         2u
#define APPLE_HVXFER_CMD_GET          3u
#define APPLE_HVXFER_CMD_PUT          4u
#define APPLE_HVXFER_CMD_CLOSE        5u
#define APPLE_HVXFER_CMD_SET_WINDOW   6u
#define APPLE_HVXFER_CMD_RESET_WINDOW 7u

/* STATUS values, s32.  Negative is always a failure. */
#define APPLE_HVXFER_ST_OK     0
#define APPLE_HVXFER_ST_INVAL  (-1)
#define APPLE_HVXFER_ST_NODEV  (-2)
#define APPLE_HVXFER_ST_IO     (-3)
#define APPLE_HVXFER_ST_RANGE  (-4)
#define APPLE_HVXFER_ST_FAULT  (-5)
#define APPLE_HVXFER_ST_BADCMD (-6)

/* TAG bit 31 selects the direction at OPEN time; the low bits are the id. */
#define APPLE_HVXFER_TAG_WRITE   0x80000000u
#define APPLE_HVXFER_TAG_ID_MASK 0x7fffffffu

/* EL2 refuses a window larger than this (HV_XFER_MAX_WINDOW). */
#define APPLE_HVXFER_MAX_WINDOW 0x4000000u /* 64 MiB */

/*
 * Default guest-owned window.  1 MiB holds any current driver package in one
 * command and is what the host end already allocates by default.  There is no
 * reason to go larger: at one VM exit per window, even 256 KiB reduces a
 * 164 KB package to a single transfer, and a bigger contiguous non-paged
 * allocation is only more likely to fail on a running system.
 */
#define APPLE_HVXFER_DEFAULT_WINDOW 0x100000u

/* -- MMIO vtable --------------------------------------------------------- */

/*
 * 32-bit accessors only, by construction: see the header comment.  `off` is a
 * byte offset inside the doorbell page and is always a multiple of 4.
 */
typedef struct apple_hvxfer_ops {
    uint32_t (*read32)(void *ctx, uint32_t off);
    void (*write32)(void *ctx, uint32_t off, uint32_t value);
    /* Called between the window stores and the CMD store, and again after
     * STATUS is read.  The KMDF build passes KeMemoryBarrier(); the host
     * tests pass NULL.  Optional. */
    void (*barrier)(void *ctx);
} apple_hvxfer_ops_t;

/* -- probe --------------------------------------------------------------- */

typedef enum apple_hvxfer_probe_reason {
    APPLE_HVXFER_PROBE_OK = 0,
    /* All-ones: the classic "nothing is decoding this address" signature.
     * m1n1's device never reads all-ones, not even for an unimplemented
     * register, precisely so this case stays distinguishable. */
    APPLE_HVXFER_PROBE_ABSENT = 1,
    /* Decoded, but not us.  A wrong-but-mapped base. */
    APPLE_HVXFER_PROBE_BAD_ID = 2,
    /* Ours, but a protocol version this driver was not written against. */
    APPLE_HVXFER_PROBE_BAD_VERSION = 3,
    /* Ours, right version, but the window it advertises is unusable: wrong
     * granule, zero, over the 64 MiB cap, or not 16 KiB aligned. Checked
     * because that size and address go straight into MmMapIoSpaceEx on the
     * host-window path, and every later alignment decision is made against
     * that granule. */
    APPLE_HVXFER_PROBE_BAD_WINDOW = 4
} apple_hvxfer_probe_reason_t;

typedef struct apple_hvxfer_probe {
    uint32_t id;
    uint32_t version;
    uint32_t features;
    uint32_t page_size;
    uint32_t win_size;
    uint32_t max_xfer;
    uint64_t win_phys;
    apple_hvxfer_probe_reason_t reason;
} apple_hvxfer_probe_t;

/*
 * Read the identification block.  Touches only read-only registers, executes
 * no command, and never writes anything -- so a probe against a base that
 * decodes to some other emulated device cannot disturb it.
 *
 * Returns true only for reason == APPLE_HVXFER_PROBE_OK.
 */
bool apple_hvxfer_probe(const apple_hvxfer_ops_t *ops, void *ctx,
                        apple_hvxfer_probe_t *out);

/* -- commands ------------------------------------------------------------ */

typedef struct apple_hvxfer_request {
    uint32_t cmd;
    uint32_t tag;
    uint32_t off;
    uint32_t len;
    bool set_name; /* write NAME before issuing (OPEN only, in practice) */
    char name[APPLE_HVXFER_NAME_SIZE];
} apple_hvxfer_request_t;

typedef struct apple_hvxfer_completion {
    int32_t status;
    uint32_t result;
    uint32_t seq;
    uint32_t errors;
} apple_hvxfer_completion_t;

typedef enum apple_hvxfer_check {
    APPLE_HVXFER_CHECK_OK = 0,
    APPLE_HVXFER_CHECK_BAD_CMD = 1,     /* not a command this driver issues */
    APPLE_HVXFER_CHECK_BAD_RANGE = 2,   /* OFF/LEN outside the window */
    APPLE_HVXFER_CHECK_BAD_NAME = 3,    /* the host would refuse this name */
    APPLE_HVXFER_CHECK_NAME_MISSING = 4 /* OPEN without a name */
} apple_hvxfer_check_t;

/*
 * Local, no-MMIO validation of a request against the active window.
 *
 * Every check here duplicates one EL2 or the Python host would make.  That is
 * the point: a doomed command still costs a full host round trip, and a
 * refused stream name costs one on a channel whose whole purpose is to avoid
 * them.  Failing locally turns a ~10 ms mistake into a ~0 us one, and keeps
 * the ERRORS counter meaning "the host declined" rather than "the guest asked
 * badly".
 */
apple_hvxfer_check_t apple_hvxfer_check(const apple_hvxfer_request_t *req,
                                        uint32_t win_size, uint32_t max_xfer);

/*
 * Issue one command and collect its completion.
 *
 * Register order is load-bearing: NAME, then TAG/OFF/LEN, then CMD last, as an
 * isolated 32-bit store -- m1n1 refuses a wider store to CMD because there is
 * no ordering in which both "OFF was set first" and "this is one access" are
 * true.  The CMD store BLOCKS for the entire host round trip (tens of ms for a
 * full window), so the caller must be at PASSIVE_LEVEL and must not hold a
 * spin lock; see AppleHvXfer.c.
 *
 * Never fails locally: call apple_hvxfer_check() first if you care.
 */
void apple_hvxfer_issue(const apple_hvxfer_ops_t *ops, void *ctx,
                        const apple_hvxfer_request_t *req,
                        apple_hvxfer_completion_t *out);

/*
 * Bind the channel to a guest-owned window.  Writes UWIN_LO/HI/SIZE and issues
 * SET_WINDOW, then re-reads WIN_LO/HI/SIZE and confirms EL2 actually bound
 * what was asked for -- a silent partial bind would corrupt every later
 * transfer, so it is checked rather than assumed.
 *
 * Returns the EL2 status (0 == bound).  APPLE_HVXFER_ST_FAULT means EL2
 * refused the range: not 16 KiB aligned, not stage-2 mapped, not physically
 * contiguous, or not inside DRAM.
 */
int32_t apple_hvxfer_set_window(const apple_hvxfer_ops_t *ops, void *ctx,
                                uint64_t phys, uint32_t size);

/* Rebind to m1n1's own window.  EL2-local, no host round trip, cannot fail.
 * MUST be issued before the guest frees a buffer it handed over, or EL2 keeps
 * a pointer into memory Windows has reused. */
void apple_hvxfer_reset_window(const apple_hvxfer_ops_t *ops, void *ctx);

/* -- helpers ------------------------------------------------------------- */

/*
 * Mirror of sanitise_name() in proxyclient/m1n1/hv/xfer.py: the host serves
 * reads only from blobs the operator published and writes only inside one
 * inbox, under a name matching ^[A-Za-z0-9][A-Za-z0-9._+-]{0,62}$.  Anything
 * else is refused there; refusing it here too costs nothing and gives a
 * precise local error instead of a generic ST_INVAL.
 */
bool apple_hvxfer_name_ok(const char *name, size_t len);

/* Clamp/round a requested window size to something EL2 will accept: a nonzero
 * multiple of 16 KiB, no larger than 64 MiB.  0 means "the default". */
uint32_t apple_hvxfer_window_size(uint32_t requested);

/*
 * Carve a 16 KiB-aligned window out of a physically contiguous allocation.
 *
 * Windows' page granule is 4 KiB, EL2's stage-2 granule is 16 KiB, so a
 * contiguous allocation is only 4 KiB-aligned in general.  The allocation must
 * therefore be over-sized by one 16 KiB page and the window placed at the
 * first 16 KiB-aligned PHYSICAL address inside it.  Aligning the virtual
 * address instead would be wrong: VA and PA are congruent only modulo 4 KiB.
 *
 * Returns false if the allocation cannot hold an aligned `want` bytes.
 */
bool apple_hvxfer_align_window(uint64_t alloc_phys, uint32_t alloc_size,
                               uint32_t want, uint32_t *offset_out,
                               uint32_t *size_out);

/* Bytes to over-allocate so apple_hvxfer_align_window() can always succeed. */
#define APPLE_HVXFER_ALIGN_SLACK APPLE_HVXFER_PAGE_SIZE

/* Human-readable EL2 status, for logs and for the usermode client. */
const char *apple_hvxfer_status_name(int32_t status);
