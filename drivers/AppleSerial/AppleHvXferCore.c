/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleHvXferCore.h"

/* Every MMIO access in this file goes through these two, and both are 32 bits
 * wide by construction.  See the "one rule that matters most" note in
 * AppleHvXferCore.h: any other width parks the guest in EL2. */
static uint32_t hvxfer_rd(const apple_hvxfer_ops_t *ops, void *ctx, uint32_t off)
{
    return ops->read32(ctx, off);
}

static void hvxfer_wr(const apple_hvxfer_ops_t *ops, void *ctx, uint32_t off,
                      uint32_t value)
{
    ops->write32(ctx, off, value);
}

static void hvxfer_barrier(const apple_hvxfer_ops_t *ops, void *ctx)
{
    if (ops->barrier != NULL)
        ops->barrier(ctx);
}

bool apple_hvxfer_probe(const apple_hvxfer_ops_t *ops, void *ctx,
                        apple_hvxfer_probe_t *out)
{
    uint32_t lo;
    uint32_t hi;

    out->id = 0;
    out->version = 0;
    out->features = 0;
    out->page_size = 0;
    out->win_size = 0;
    out->max_xfer = 0;
    out->win_phys = 0;
    out->reason = APPLE_HVXFER_PROBE_ABSENT;

    out->id = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_ID);
    if (out->id == 0xffffffffu) {
        /* Nothing decoded the address.  Note this is NOT how a missing hv_xfer
         * presents on this platform -- an unmapped IPA takes a stage-2 abort
         * and never returns a value at all -- but a bus that does return
         * all-ones must not be mistaken for a device. */
        out->reason = APPLE_HVXFER_PROBE_ABSENT;
        return false;
    }
    if (out->id != APPLE_HVXFER_ID) {
        out->reason = APPLE_HVXFER_PROBE_BAD_ID;
        return false;
    }

    out->version = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_VERSION);
    if (out->version != APPLE_HVXFER_VERSION) {
        /* Refuse rather than guess.  A version bump can move a register, and
         * the failure mode of guessing wrong is silent data corruption in a
         * window that is real DRAM. */
        out->reason = APPLE_HVXFER_PROBE_BAD_VERSION;
        return false;
    }

    out->features = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_FEATURES);
    out->page_size = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_PAGESIZE);
    lo = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_WIN_LO);
    hi = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_WIN_HI);
    out->win_phys = ((uint64_t)hi << 32) | (uint64_t)lo;
    out->win_size = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_WIN_SIZE);
    out->max_xfer = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_MAX_XFER);

    /* PAGESIZE is the granule every later alignment decision is made against,
     * so a value this driver does not understand is fatal to the channel even
     * though ID and VERSION matched. */
    if (out->page_size != APPLE_HVXFER_PAGE_SIZE || out->win_size == 0u ||
        out->win_size > APPLE_HVXFER_MAX_WINDOW ||
        (out->win_size & (APPLE_HVXFER_PAGE_SIZE - 1u)) != 0u ||
        (out->win_phys & (APPLE_HVXFER_PAGE_SIZE - 1u)) != 0u) {
        out->reason = APPLE_HVXFER_PROBE_BAD_WINDOW;
        return false;
    }

    out->reason = APPLE_HVXFER_PROBE_OK;
    return true;
}

bool apple_hvxfer_name_ok(const char *name, size_t len)
{
    size_t i;

    if (name == NULL || len == 0u || len > APPLE_HVXFER_NAME_SIZE - 1u)
        return false;

    for (i = 0; i < len; i++) {
        char c = name[i];
        bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9');

        if (i == 0u) {
            /* The host's regex anchors on an alphanumeric first character, so
             * ".." and "-rf" and a leading dot are all refused before they can
             * mean anything to a path. */
            if (!alnum)
                return false;
            continue;
        }
        if (!alnum && c != '.' && c != '_' && c != '+' && c != '-')
            return false;
    }
    return true;
}

apple_hvxfer_check_t apple_hvxfer_check(const apple_hvxfer_request_t *req,
                                        uint32_t win_size, uint32_t max_xfer)
{
    size_t name_len = 0;

    switch (req->cmd) {
    case APPLE_HVXFER_CMD_NOP:
    case APPLE_HVXFER_CMD_PING:
    case APPLE_HVXFER_CMD_CLOSE:
        break;

    case APPLE_HVXFER_CMD_OPEN:
        if (!req->set_name)
            return APPLE_HVXFER_CHECK_NAME_MISSING;
        break;

    case APPLE_HVXFER_CMD_GET:
    case APPLE_HVXFER_CMD_PUT:
        /* Exactly EL2's own test in xfer_execute(), written the same way so a
         * reader can see it is the same test: no zero-length transfer, the
         * offset inside the window, and the length expressed as a remainder so
         * it cannot overflow. */
        if (req->len == 0u || req->off >= win_size ||
            req->len > win_size - req->off)
            return APPLE_HVXFER_CHECK_BAD_RANGE;
        if (max_xfer != 0u && req->len > max_xfer)
            return APPLE_HVXFER_CHECK_BAD_RANGE;
        break;

    default:
        /* SET_WINDOW and RESET_WINDOW have their own entry points, and
         * anything else is not a command at all. */
        return APPLE_HVXFER_CHECK_BAD_CMD;
    }

    if (req->set_name) {
        while (name_len < APPLE_HVXFER_NAME_SIZE &&
               req->name[name_len] != '\0')
            name_len++;
        if (name_len >= APPLE_HVXFER_NAME_SIZE)
            return APPLE_HVXFER_CHECK_BAD_NAME; /* not NUL-terminated */
        if (!apple_hvxfer_name_ok(req->name, name_len))
            return APPLE_HVXFER_CHECK_BAD_NAME;
    }

    return APPLE_HVXFER_CHECK_OK;
}

/* NAME is a 64-byte little-endian byte array in the doorbell page.  m1n1
 * accepts 1/2/4/8-byte accesses to it, but this driver uses 32-bit stores
 * only -- 16 of them -- both to keep the "no non-32-bit access, ever"
 * invariant total and because 64 byte-stores would be 64 VM exits. */
static void hvxfer_write_name(const apple_hvxfer_ops_t *ops, void *ctx,
                              const char *name)
{
    uint32_t i;
    bool done = false;

    for (i = 0; i < APPLE_HVXFER_NAME_SIZE; i += 4u) {
        uint32_t word = 0;
        uint32_t b;

        for (b = 0; b < 4u; b++) {
            unsigned char c;

            if (done) {
                c = 0u;
            } else {
                c = (unsigned char)name[i + b];
                if (c == 0u)
                    done = true;
            }
            word |= (uint32_t)c << (8u * b);
        }
        hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_NAME + i, word);
    }
}

void apple_hvxfer_issue(const apple_hvxfer_ops_t *ops, void *ctx,
                        const apple_hvxfer_request_t *req,
                        apple_hvxfer_completion_t *out)
{
    if (req->set_name)
        hvxfer_write_name(ops, ctx, req->name);

    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_TAG, req->tag);
    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_OFF, req->off);
    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_LEN, req->len);

    /*
     * Publish the window before the doorbell.
     *
     * On a PUT the guest has just filled the window with ordinary cached
     * stores that never trapped, and EL2 is about to read that memory through
     * its own write-back mapping.  Both views are Normal WB inner-shareable so
     * they are coherent in hardware, but coherency is not ordering: without a
     * barrier the CMD store may be observed before the window stores.  This
     * DMB is what makes "fill the window, then ring" mean what it says.
     */
    hvxfer_barrier(ops, ctx);

    /* Blocks for the whole host round trip.  PASSIVE_LEVEL only. */
    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_CMD, req->cmd);

    /* And after: on a GET, EL2 wrote the window while this store was parked.
     * Read STATUS only once the doorbell store has completed, and do not let
     * a later window load be hoisted above it. */
    hvxfer_barrier(ops, ctx);

    out->status = (int32_t)hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_STATUS);
    out->result = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_RESULT);
    out->seq = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_SEQ);
    out->errors = hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_ERRORS);
}

int32_t apple_hvxfer_set_window(const apple_hvxfer_ops_t *ops, void *ctx,
                                uint64_t phys, uint32_t size)
{
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    uint64_t bound;
    uint32_t i;

    for (i = 0; i < APPLE_HVXFER_NAME_SIZE; i++)
        req.name[i] = '\0';
    req.cmd = APPLE_HVXFER_CMD_SET_WINDOW;
    req.tag = 0;
    req.off = 0;
    req.len = 0;
    req.set_name = false;

    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_UWIN_LO, (uint32_t)phys);
    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_UWIN_HI, (uint32_t)(phys >> 32));
    hvxfer_wr(ops, ctx, APPLE_HVXFER_REG_UWIN_SIZE, size);

    /* SET_WINDOW is EL2-local: no proxy event, so this store returns fast. */
    apple_hvxfer_issue(ops, ctx, &req, &done);
    if (done.status != APPLE_HVXFER_ST_OK)
        return done.status;

    /*
     * Confirm the bind rather than trust it.  EL2 reports the window it is
     * actually using in WIN_*, and every subsequent GET/PUT is aimed at that
     * range: if it somehow differs from what was asked for, the transfers
     * would land in memory this driver does not own.  Treat a mismatch as a
     * refusal.
     */
    bound = ((uint64_t)hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_WIN_HI) << 32) |
            (uint64_t)hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_WIN_LO);
    if (bound != phys ||
        hvxfer_rd(ops, ctx, APPLE_HVXFER_REG_WIN_SIZE) != size) {
        /*
         * Unbind before reporting the failure.
         *
         * The two ST_FAULT returns from this function mean opposite things
         * about hypervisor state. The one above is EL2 refusing the range, so
         * nothing was bound. This one is the command having SUCCEEDED -- EL2
         * already did `dev->win = pa` -- and only the defensive read-back
         * disagreeing. The caller's contract is "non-zero means it did not
         * work, free your buffer", so leaving EL2 bound here would hand the
         * hypervisor a pointer into memory Windows is about to reuse. Make the
         * two returns mean the same thing.
         */
        apple_hvxfer_reset_window(ops, ctx);
        return APPLE_HVXFER_ST_FAULT;
    }

    return APPLE_HVXFER_ST_OK;
}

void apple_hvxfer_reset_window(const apple_hvxfer_ops_t *ops, void *ctx)
{
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    uint32_t i;

    for (i = 0; i < APPLE_HVXFER_NAME_SIZE; i++)
        req.name[i] = '\0';
    req.cmd = APPLE_HVXFER_CMD_RESET_WINDOW;
    req.tag = 0;
    req.off = 0;
    req.len = 0;
    req.set_name = false;

    apple_hvxfer_issue(ops, ctx, &req, &done);
}

uint32_t apple_hvxfer_window_size(uint32_t requested)
{
    uint32_t size = requested != 0u ? requested : APPLE_HVXFER_DEFAULT_WINDOW;

    if (size > APPLE_HVXFER_MAX_WINDOW)
        size = APPLE_HVXFER_MAX_WINDOW;

    /* Round UP to the granule, then re-cap: rounding down could turn a small
     * explicit request into zero, and zero is the one value EL2 refuses. */
    size = (size + (APPLE_HVXFER_PAGE_SIZE - 1u)) & ~(APPLE_HVXFER_PAGE_SIZE - 1u);
    if (size == 0u || size > APPLE_HVXFER_MAX_WINDOW)
        size = APPLE_HVXFER_MAX_WINDOW;

    return size;
}

bool apple_hvxfer_align_window(uint64_t alloc_phys, uint32_t alloc_size,
                               uint32_t want, uint32_t *offset_out,
                               uint32_t *size_out)
{
    uint64_t misalign;
    uint32_t offset;

    *offset_out = 0;
    *size_out = 0;

    if (want == 0u || (want & (APPLE_HVXFER_PAGE_SIZE - 1u)) != 0u)
        return false;

    misalign = alloc_phys & (uint64_t)(APPLE_HVXFER_PAGE_SIZE - 1u);
    offset = misalign == 0u
                 ? 0u
                 : (uint32_t)((uint64_t)APPLE_HVXFER_PAGE_SIZE - misalign);

    if (offset > alloc_size || want > alloc_size - offset)
        return false;

    *offset_out = offset;
    *size_out = want;
    return true;
}

const char *apple_hvxfer_status_name(int32_t status)
{
    switch (status) {
    case APPLE_HVXFER_ST_OK:
        return "OK";
    case APPLE_HVXFER_ST_INVAL:
        return "INVAL";
    case APPLE_HVXFER_ST_NODEV:
        return "NODEV";
    case APPLE_HVXFER_ST_IO:
        return "IO";
    case APPLE_HVXFER_ST_RANGE:
        return "RANGE";
    case APPLE_HVXFER_ST_FAULT:
        return "FAULT";
    case APPLE_HVXFER_ST_BADCMD:
        return "BADCMD";
    default:
        return "UNKNOWN";
    }
}
