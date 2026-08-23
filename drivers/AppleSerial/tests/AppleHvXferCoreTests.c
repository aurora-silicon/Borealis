/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

/*
 * Host tests for the guest side of m1n1's hv_xfer bulk channel.
 *
 * These are not unit tests of arithmetic helpers.  The bulk of this file is a
 * SIMULATOR of the other end: sim_read_reg()/sim_write_reg()/sim_execute()
 * below are transcribed from m1n1's src/hv_xfer.c, and sim_host_*() from
 * proxyclient/m1n1/hv/xfer.py, including the parts that refuse things -- the
 * isolated-32-bit-store rule for CMD, the SET_WINDOW validation, the
 * range checks, the name sanitiser, and the "unimplemented registers read 0,
 * never all-ones" rule.  The guest sequencer is then driven against it for a
 * full multi-chunk file in both directions and the bytes are compared.
 *
 * The point is that the expensive failure of this channel is not a crash, it
 * is silent corruption of a driver package that then gets installed.  A test
 * that only checked return codes would not catch a window offset bug.  This
 * one moves real bytes through the same code path the driver uses and diffs
 * them.
 *
 * It also records every MMIO access the sequencer makes, and asserts the
 * properties m1n1 would fault on: 4-byte aligned, inside the register page,
 * NAME accesses inside NAME, and CMD written last.  In m1n1 a refused access
 * makes handle_xfer() return false, which ends in hv_exc_proxy(EXC_SYNC) --
 * the guest parks in the hypervisor shell and the machine needs a human.  So
 * "we never issue one" is a correctness property worth asserting, not a style
 * preference.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleHvXferCore.h"

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-hvxfer: FAIL: %s\n", what);
        exit(1);
    }
}

/* -- simulated guest physical memory ------------------------------------- */

#define SIM_RAM_BASE 0x10000000000ULL
#define SIM_RAM_SIZE (8u * 1024u * 1024u)

/* m1n1's own carve-out window, as attach_xfer() would allocate it. */
#define SIM_OWN_WIN  (SIM_RAM_BASE + 0x100000ULL)
#define SIM_OWN_SIZE 0x100000u

/* The "guest-owned" buffer this driver would hand over with SET_WINDOW. */
#define SIM_GUEST_WIN  (SIM_RAM_BASE + 0x400000ULL)
#define SIM_GUEST_SIZE 0x40000u

#define SIM_MAX_ACCESS 4096

typedef struct {
    uint32_t offset;
    int write;
    uint32_t value;
} sim_access_t;

/* -- simulated host engine (proxyclient/m1n1/hv/xfer.py) ------------------ */

#define SIM_BLOB_MAX 1048576u

typedef struct {
    /* One published blob and one inbox file is enough to exercise every
     * branch; the real engine keeps dictionaries of both. */
    char published_name[APPLE_HVXFER_NAME_SIZE];
    unsigned char *published;
    uint32_t published_len;

    char inbox_name[APPLE_HVXFER_NAME_SIZE];
    unsigned char *inbox;
    uint32_t inbox_len;
    int inbox_committed;

    /* Open stream, keyed like the host does on TAG's low 31 bits. */
    int stream_open;
    int stream_write;
    uint32_t stream_id;
    uint32_t stream_pos;

    int refused_names;
} sim_host_t;

/* -- simulated EL2 device (src/hv_xfer.c) -------------------------------- */

typedef struct {
    unsigned char *ram;

    uint64_t own_win;
    uint32_t own_size;
    uint64_t win;      /* physical base of the active window */
    uint64_t win_ipa;  /* what WIN_LO/WIN_HI report */
    uint32_t win_size;

    uint32_t features;
    uint32_t off, len, tag, last_cmd, seq, errors, result;
    int32_t status;
    uint32_t uwin_lo, uwin_hi, uwin_size;
    unsigned char name[APPLE_HVXFER_NAME_SIZE];

    /* Set when the guest made an access m1n1's handle_xfer() would have
     * refused. In the real system that is a stage-2 abort into the hypervisor
     * shell, so it must never happen. */
    int fatal;

    sim_access_t access[SIM_MAX_ACCESS];
    size_t accesses;

    /* Overrides so the probe and read-back failure paths can be exercised. */
    int force_absent;
    /* Added to whatever WIN_LO/WIN_HI report, so a device that binds one
     * range and advertises another can be simulated. */
    uint64_t lie_win_offset;
    uint32_t force_id;
    uint32_t force_version;
    uint32_t force_pagesize;

    sim_host_t host;
} sim_t;

static unsigned char *sim_ptr(sim_t *sim, uint64_t phys)
{
    check(phys >= SIM_RAM_BASE && phys < SIM_RAM_BASE + SIM_RAM_SIZE,
          "simulated physical address inside RAM");
    return sim->ram + (size_t)(phys - SIM_RAM_BASE);
}

/* sanitise_name() from proxyclient/m1n1/hv/xfer.py. */
static int sim_host_name(const unsigned char *raw, char *out)
{
    size_t i;
    size_t len = 0;

    while (len < APPLE_HVXFER_NAME_SIZE && raw[len] != 0)
        len++;
    if (len == 0 || len >= APPLE_HVXFER_NAME_SIZE)
        return 0;
    for (i = 0; i < len; i++) {
        char c = (char)raw[i];
        int alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9');
        if (i == 0) {
            if (!alnum)
                return 0;
        } else if (!alnum && c != '.' && c != '_' && c != '+' && c != '-') {
            return 0;
        }
        out[i] = c;
    }
    out[len] = '\0';
    return 1;
}

static int32_t sim_host_dispatch(sim_t *sim, uint32_t cmd, uint32_t *result)
{
    sim_host_t *h = &sim->host;
    char name[APPLE_HVXFER_NAME_SIZE];
    uint32_t sid = sim->tag & APPLE_HVXFER_TAG_ID_MASK;

    *result = 0;

    switch (cmd) {
    case APPLE_HVXFER_CMD_PING:
        *result = APPLE_HVXFER_VERSION;
        return APPLE_HVXFER_ST_OK;

    case APPLE_HVXFER_CMD_OPEN:
        if (!sim_host_name(sim->name, name)) {
            h->refused_names++;
            return APPLE_HVXFER_ST_INVAL;
        }
        h->stream_open = 1;
        h->stream_id = sid;
        h->stream_pos = 0;
        if ((sim->tag & APPLE_HVXFER_TAG_WRITE) != 0) {
            h->stream_write = 1;
            memcpy(h->inbox_name, name, sizeof(name));
            h->inbox_len = 0;
            h->inbox_committed = 0;
            return APPLE_HVXFER_ST_OK;
        }
        h->stream_write = 0;
        if (strcmp(name, h->published_name) != 0) {
            h->stream_open = 0;
            return APPLE_HVXFER_ST_NODEV;
        }
        *result = h->published_len;
        return APPLE_HVXFER_ST_OK;

    case APPLE_HVXFER_CMD_GET: {
        uint32_t remaining;
        uint32_t take;

        if (!h->stream_open || h->stream_id != sid || h->stream_write)
            return APPLE_HVXFER_ST_INVAL;
        remaining = h->published_len - h->stream_pos;
        take = sim->len < remaining ? sim->len : remaining;
        if (take == 0)
            return APPLE_HVXFER_ST_OK; /* EOF */
        memcpy(sim_ptr(sim, sim->win + sim->off), h->published + h->stream_pos,
               take);
        h->stream_pos += take;
        *result = take;
        return APPLE_HVXFER_ST_OK;
    }

    case APPLE_HVXFER_CMD_PUT:
        if (!h->stream_open || h->stream_id != sid || !h->stream_write)
            return APPLE_HVXFER_ST_INVAL;
        check(h->inbox_len + sim->len <= SIM_BLOB_MAX, "inbox does not overflow");
        memcpy(h->inbox + h->inbox_len, sim_ptr(sim, sim->win + sim->off),
               sim->len);
        h->inbox_len += sim->len;
        *result = sim->len;
        return APPLE_HVXFER_ST_OK;

    case APPLE_HVXFER_CMD_CLOSE:
        if (!h->stream_open || h->stream_id != sid)
            return APPLE_HVXFER_ST_INVAL;
        h->stream_open = 0;
        if (h->stream_write) {
            h->inbox_committed = 1;
            *result = h->inbox_len;
        } else {
            *result = h->stream_pos;
        }
        return APPLE_HVXFER_ST_OK;

    default:
        return APPLE_HVXFER_ST_BADCMD;
    }
}

/* xfer_validate_window() from src/hv_xfer.c. */
static int sim_validate_window(uint64_t ipa, uint64_t size, uint64_t *pa)
{
    if (size == 0 || size > APPLE_HVXFER_MAX_WINDOW)
        return -1;
    if ((ipa & (APPLE_HVXFER_PAGE_SIZE - 1)) != 0 ||
        (size & (APPLE_HVXFER_PAGE_SIZE - 1)) != 0)
        return -1;
    if (ipa + size < ipa)
        return -1;
    /* The identity stage-2 mapping means IPA == PA; the DRAM bound is the
     * check that stops a guest aiming a bulk write at an MMIO aperture. */
    if (ipa < SIM_RAM_BASE || ipa + size > SIM_RAM_BASE + SIM_RAM_SIZE)
        return -1;
    *pa = ipa;
    return 0;
}

/* xfer_execute() from src/hv_xfer.c. */
static void sim_execute(sim_t *sim, uint32_t cmd)
{
    sim->last_cmd = cmd;
    sim->status = APPLE_HVXFER_ST_OK;
    sim->result = 0;

    switch (cmd) {
    case APPLE_HVXFER_CMD_NOP:
        break;

    case APPLE_HVXFER_CMD_PING:
    case APPLE_HVXFER_CMD_OPEN:
    case APPLE_HVXFER_CMD_CLOSE:
        sim->status = sim_host_dispatch(sim, cmd, &sim->result);
        if (sim->status == APPLE_HVXFER_ST_OK)
            sim->features |= APPLE_HVXFER_FEAT_HOST;
        break;

    case APPLE_HVXFER_CMD_GET:
    case APPLE_HVXFER_CMD_PUT:
        if (sim->len == 0 || sim->off >= sim->win_size ||
            sim->len > sim->win_size - sim->off) {
            sim->status = APPLE_HVXFER_ST_RANGE;
            break;
        }
        sim->status = sim_host_dispatch(sim, cmd, &sim->result);
        if (sim->status == APPLE_HVXFER_ST_OK)
            sim->features |= APPLE_HVXFER_FEAT_HOST;
        break;

    case APPLE_HVXFER_CMD_SET_WINDOW: {
        uint64_t ipa = ((uint64_t)sim->uwin_hi << 32) | sim->uwin_lo;
        uint64_t pa = 0;

        if (sim_validate_window(ipa, sim->uwin_size, &pa) < 0) {
            sim->status = APPLE_HVXFER_ST_FAULT;
            break;
        }
        sim->win = pa;
        sim->win_ipa = ipa;
        sim->win_size = sim->uwin_size;
        break;
    }

    case APPLE_HVXFER_CMD_RESET_WINDOW:
        sim->win = sim->own_win;
        sim->win_ipa = sim->own_win;
        sim->win_size = sim->own_size;
        break;

    default:
        sim->status = APPLE_HVXFER_ST_BADCMD;
        break;
    }

    if (sim->status != APPLE_HVXFER_ST_OK) {
        sim->errors++;
        sim->result = 0;
    } else {
        sim->seq++;
    }
}

/* xfer_read_reg() from src/hv_xfer.c. */
static uint32_t sim_read_reg(sim_t *sim, uint32_t off)
{
    switch (off) {
    case APPLE_HVXFER_REG_ID:
        return sim->force_absent ? 0xffffffffu : sim->force_id;
    case APPLE_HVXFER_REG_VERSION:
        return sim->force_version;
    case APPLE_HVXFER_REG_FEATURES:
        return sim->features;
    case APPLE_HVXFER_REG_PAGESIZE:
        return sim->force_pagesize;
    case APPLE_HVXFER_REG_WIN_LO:
        return (uint32_t)(sim->win_ipa + sim->lie_win_offset);
    case APPLE_HVXFER_REG_WIN_HI:
        return (uint32_t)((sim->win_ipa + sim->lie_win_offset) >> 32);
    case APPLE_HVXFER_REG_WIN_SIZE:
        return sim->win_size;
    case APPLE_HVXFER_REG_MAX_XFER:
        return sim->win_size;
    case APPLE_HVXFER_REG_CMD:
        return sim->last_cmd;
    case APPLE_HVXFER_REG_OFF:
        return sim->off;
    case APPLE_HVXFER_REG_LEN:
        return sim->len;
    case APPLE_HVXFER_REG_TAG:
        return sim->tag;
    case APPLE_HVXFER_REG_STATUS:
        return (uint32_t)sim->status;
    case APPLE_HVXFER_REG_RESULT:
        return sim->result;
    case APPLE_HVXFER_REG_SEQ:
        return sim->seq;
    case APPLE_HVXFER_REG_ERRORS:
        return sim->errors;
    case APPLE_HVXFER_REG_UWIN_LO:
        return sim->uwin_lo;
    case APPLE_HVXFER_REG_UWIN_HI:
        return sim->uwin_hi;
    case APPLE_HVXFER_REG_UWIN_SIZE:
        return sim->uwin_size;
    default:
        /* Zero, never all-ones: "present but unimplemented" must stay
         * distinguishable from "nothing decoded this". */
        return 0;
    }
}

/* xfer_write_reg() from src/hv_xfer.c, always with isolated32 == true because
 * this driver only ever issues 32-bit stores. */
static void sim_write_reg(sim_t *sim, uint32_t off, uint32_t val)
{
    switch (off) {
    case APPLE_HVXFER_REG_CMD:
        sim_execute(sim, val);
        break;
    case APPLE_HVXFER_REG_OFF:
        sim->off = val;
        break;
    case APPLE_HVXFER_REG_LEN:
        sim->len = val;
        break;
    case APPLE_HVXFER_REG_TAG:
        sim->tag = val;
        break;
    case APPLE_HVXFER_REG_UWIN_LO:
        sim->uwin_lo = val;
        break;
    case APPLE_HVXFER_REG_UWIN_HI:
        sim->uwin_hi = val;
        break;
    case APPLE_HVXFER_REG_UWIN_SIZE:
        sim->uwin_size = val;
        break;
    default:
        break; /* read-only or reserved: absorbed */
    }
}

/* handle_xfer() from src/hv_xfer.c, restricted to the 4-byte case. Anything
 * it would have refused sets ->fatal instead of returning false, because in
 * the real system "returns false" means the guest is parked in EL2. */
static void sim_record(sim_t *sim, uint32_t off, int write, uint32_t value)
{
    check(sim->accesses < SIM_MAX_ACCESS, "access trace does not overflow");
    sim->access[sim->accesses].offset = off;
    sim->access[sim->accesses].write = write;
    sim->access[sim->accesses].value = value;
    sim->accesses++;

    if (off >= APPLE_HVXFER_REGS_SIZE)
        sim->fatal++;
    else if (off >= APPLE_HVXFER_REG_NAME &&
             off < APPLE_HVXFER_REG_NAME + APPLE_HVXFER_NAME_SIZE) {
        if (off + 4u > APPLE_HVXFER_REG_NAME + APPLE_HVXFER_NAME_SIZE)
            sim->fatal++;
    } else if ((off & 3u) != 0) {
        sim->fatal++;
    }
}

static uint32_t sim_read32(void *ctx, uint32_t off)
{
    sim_t *sim = (sim_t *)ctx;
    uint32_t value;

    if (off >= APPLE_HVXFER_REG_NAME &&
        off < APPLE_HVXFER_REG_NAME + APPLE_HVXFER_NAME_SIZE) {
        uint32_t pos = off - APPLE_HVXFER_REG_NAME;
        uint32_t i;

        value = 0;
        for (i = 0; i < 4u && pos + i < APPLE_HVXFER_NAME_SIZE; i++)
            value |= (uint32_t)sim->name[pos + i] << (8u * i);
    } else {
        value = sim_read_reg(sim, off);
    }
    sim_record(sim, off, 0, value);
    return value;
}

static void sim_write32(void *ctx, uint32_t off, uint32_t value)
{
    sim_t *sim = (sim_t *)ctx;

    sim_record(sim, off, 1, value);
    if (off >= APPLE_HVXFER_REG_NAME &&
        off < APPLE_HVXFER_REG_NAME + APPLE_HVXFER_NAME_SIZE) {
        uint32_t pos = off - APPLE_HVXFER_REG_NAME;
        uint32_t i;

        for (i = 0; i < 4u && pos + i < APPLE_HVXFER_NAME_SIZE; i++)
            sim->name[pos + i] = (unsigned char)((value >> (8u * i)) & 0xffu);
        return;
    }
    sim_write_reg(sim, off, value);
}

static const apple_hvxfer_ops_t sim_ops = {sim_read32, sim_write32, NULL};

static sim_t *sim_new(void)
{
    sim_t *sim = calloc(1, sizeof(*sim));

    check(sim != NULL, "sim allocation");
    sim->ram = calloc(1, SIM_RAM_SIZE);
    check(sim->ram != NULL, "sim RAM allocation");
    sim->host.published = calloc(1, SIM_BLOB_MAX);
    sim->host.inbox = calloc(1, SIM_BLOB_MAX);
    check(sim->host.published != NULL && sim->host.inbox != NULL,
          "sim host allocations");

    sim->own_win = SIM_OWN_WIN;
    sim->own_size = SIM_OWN_SIZE;
    sim->win = SIM_OWN_WIN;
    sim->win_ipa = SIM_OWN_WIN;
    sim->win_size = SIM_OWN_SIZE;
    sim->features = APPLE_HVXFER_FEAT_SET_WINDOW;
    sim->force_id = APPLE_HVXFER_ID;
    sim->force_version = APPLE_HVXFER_VERSION;
    sim->force_pagesize = APPLE_HVXFER_PAGE_SIZE;
    return sim;
}

static void sim_free(sim_t *sim)
{
    free(sim->host.published);
    free(sim->host.inbox);
    free(sim->ram);
    free(sim);
}

/* -- tests --------------------------------------------------------------- */

/*
 * Offsets are ABI shared with m1n1 across two repositories. They are pinned
 * here as literals rather than as expressions so that a change on either side
 * shows up as a diff on a number, and tests/test_hvxfer_abi_parity.py
 * re-derives the same numbers from m1n1's src/hv_xfer.h when it is present.
 */
static void test_abi(void)
{
    check(APPLE_HVXFER_REG_ID == 0x000, "REG_ID offset");
    check(APPLE_HVXFER_REG_VERSION == 0x004, "REG_VERSION offset");
    check(APPLE_HVXFER_REG_FEATURES == 0x008, "REG_FEATURES offset");
    check(APPLE_HVXFER_REG_PAGESIZE == 0x00c, "REG_PAGESIZE offset");
    check(APPLE_HVXFER_REG_WIN_LO == 0x010, "REG_WIN_LO offset");
    check(APPLE_HVXFER_REG_WIN_HI == 0x014, "REG_WIN_HI offset");
    check(APPLE_HVXFER_REG_WIN_SIZE == 0x018, "REG_WIN_SIZE offset");
    check(APPLE_HVXFER_REG_MAX_XFER == 0x01c, "REG_MAX_XFER offset");
    check(APPLE_HVXFER_REG_CMD == 0x020, "REG_CMD offset");
    check(APPLE_HVXFER_REG_OFF == 0x024, "REG_OFF offset");
    check(APPLE_HVXFER_REG_LEN == 0x028, "REG_LEN offset");
    check(APPLE_HVXFER_REG_TAG == 0x02c, "REG_TAG offset");
    check(APPLE_HVXFER_REG_STATUS == 0x030, "REG_STATUS offset");
    check(APPLE_HVXFER_REG_RESULT == 0x034, "REG_RESULT offset");
    check(APPLE_HVXFER_REG_SEQ == 0x038, "REG_SEQ offset");
    check(APPLE_HVXFER_REG_ERRORS == 0x03c, "REG_ERRORS offset");
    check(APPLE_HVXFER_REG_UWIN_LO == 0x040, "REG_UWIN_LO offset");
    check(APPLE_HVXFER_REG_UWIN_HI == 0x044, "REG_UWIN_HI offset");
    check(APPLE_HVXFER_REG_UWIN_SIZE == 0x048, "REG_UWIN_SIZE offset");
    check(APPLE_HVXFER_REG_NAME == 0x080, "REG_NAME offset");

    /* 'HVXF' little-endian, as m1n1 spells it. */
    check(APPLE_HVXFER_ID == 0x46585648u, "ID magic");
    check(APPLE_HVXFER_ID == (((uint32_t)'F' << 24) | ((uint32_t)'X' << 16) |
                              ((uint32_t)'V' << 8) | (uint32_t)'H'),
          "ID magic spells HVXF little-endian");
    check(APPLE_HVXFER_VERSION == 1, "protocol version");
    check(APPLE_HVXFER_NAME_SIZE == 64, "NAME size");
    check(APPLE_HVXFER_PAGE_SIZE == 0x4000, "EL2 granule is 16 KiB");
    check(APPLE_HVXFER_REGS_SIZE == 0x4000, "doorbell page is 16 KiB");
    check(APPLE_HVXFER_MAX_WINDOW == (64u << 20), "window cap is 64 MiB");

    check(APPLE_HVXFER_CMD_NOP == 0 && APPLE_HVXFER_CMD_PING == 1 &&
              APPLE_HVXFER_CMD_OPEN == 2 && APPLE_HVXFER_CMD_GET == 3 &&
              APPLE_HVXFER_CMD_PUT == 4 && APPLE_HVXFER_CMD_CLOSE == 5 &&
              APPLE_HVXFER_CMD_SET_WINDOW == 6 &&
              APPLE_HVXFER_CMD_RESET_WINDOW == 7,
          "command numbering");
    check(APPLE_HVXFER_ST_OK == 0 && APPLE_HVXFER_ST_INVAL == -1 &&
              APPLE_HVXFER_ST_NODEV == -2 && APPLE_HVXFER_ST_IO == -3 &&
              APPLE_HVXFER_ST_RANGE == -4 && APPLE_HVXFER_ST_FAULT == -5 &&
              APPLE_HVXFER_ST_BADCMD == -6,
          "status numbering");
    check(APPLE_HVXFER_TAG_WRITE == 0x80000000u, "TAG write bit");

    /* NAME must be reachable by whole 32-bit stores with none straddling the
     * end -- m1n1 refuses pos + bytes > NAME_SIZE. */
    check(APPLE_HVXFER_NAME_SIZE % 4u == 0u, "NAME is a whole number of words");
    check(APPLE_HVXFER_REG_NAME % 4u == 0u, "NAME is word aligned");
    check(APPLE_HVXFER_REG_NAME + APPLE_HVXFER_NAME_SIZE <=
              APPLE_HVXFER_REGS_SIZE,
          "NAME fits in the doorbell page");
}

static void test_probe(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_probe_t probe;

    check(apple_hvxfer_probe(&sim_ops, sim, &probe), "probe succeeds");
    check(probe.reason == APPLE_HVXFER_PROBE_OK, "probe reason OK");
    check(probe.id == APPLE_HVXFER_ID, "probe reports the ID");
    check(probe.version == APPLE_HVXFER_VERSION, "probe reports the version");
    check(probe.page_size == APPLE_HVXFER_PAGE_SIZE, "probe reports PAGESIZE");
    check(probe.win_phys == SIM_OWN_WIN, "probe reports the window base");
    check(probe.win_size == SIM_OWN_SIZE, "probe reports the window size");
    check((probe.features & APPLE_HVXFER_FEAT_SET_WINDOW) != 0,
          "probe sees SET_WINDOW");

    /* A probe must not execute anything or disturb the device: read-only. */
    check(sim->seq == 0 && sim->errors == 0 && sim->last_cmd == 0,
          "probe executes no command");
    {
        size_t i;
        for (i = 0; i < sim->accesses; i++)
            check(!sim->access[i].write, "probe issues no writes");
    }
    check(sim->fatal == 0, "probe issues no refusable access");

    /* All-ones is the "nothing decoded this" signature. */
    sim->force_absent = 1;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "all-ones fails probe");
    check(probe.reason == APPLE_HVXFER_PROBE_ABSENT, "all-ones reads ABSENT");
    sim->force_absent = 0;

    /* A base that decodes to something else. */
    sim->force_id = 0x12345678u;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "wrong ID fails probe");
    check(probe.reason == APPLE_HVXFER_PROBE_BAD_ID, "wrong ID reads BAD_ID");
    check(probe.id == 0x12345678u, "the observed ID is reported back");
    sim->force_id = APPLE_HVXFER_ID;

    sim->force_version = 2;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "version 2 fails probe");
    check(probe.reason == APPLE_HVXFER_PROBE_BAD_VERSION, "reads BAD_VERSION");
    sim->force_version = APPLE_HVXFER_VERSION;

    /* A granule this driver does not understand invalidates every alignment
     * decision it would go on to make. */
    sim->force_pagesize = 0x1000;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "4 KiB granule fails");
    check(probe.reason == APPLE_HVXFER_PROBE_BAD_WINDOW, "reads BAD_WINDOW");
    sim->force_pagesize = APPLE_HVXFER_PAGE_SIZE;

    /* A window size the device could not legally have. On the host-window
     * path this value goes straight into MmMapIoSpaceEx as a length. */
    sim->win_size = APPLE_HVXFER_MAX_WINDOW + APPLE_HVXFER_PAGE_SIZE;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "over-cap window fails");
    check(probe.reason == APPLE_HVXFER_PROBE_BAD_WINDOW,
          "an over-cap window reads BAD_WINDOW");
    sim->win_size = SIM_OWN_SIZE;

    /* A window base that is not on EL2's granule. */
    sim->win_ipa = SIM_OWN_WIN + 0x1000;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "misaligned base fails");
    check(probe.reason == APPLE_HVXFER_PROBE_BAD_WINDOW,
          "a misaligned window base reads BAD_WINDOW");
    sim->win_ipa = SIM_OWN_WIN;

    /*
     * A probe that failed early must leave the fields it never read at zero,
     * not at whatever a previous probe of a different device saw. The driver
     * copies the whole block into its context on failure and reports it from
     * IOCTL_APPLE_HVXFER_INFO, so a stale Features beside a fresh Id would be
     * actively misleading in exactly the situation that reporting exists for.
     * (BAD_WINDOW is the one failure that legitimately HAS read them, which is
     * why this uses BAD_ID.)
     */
    check(probe.features != 0, "the BAD_WINDOW probe above did read FEATURES");
    sim->force_id = 0xdeadbeefu;
    check(!apple_hvxfer_probe(&sim_ops, sim, &probe), "wrong ID fails again");
    check(probe.reason == APPLE_HVXFER_PROBE_BAD_ID, "still BAD_ID");
    check(probe.features == 0 && probe.page_size == 0 && probe.win_size == 0 &&
              probe.max_xfer == 0 && probe.win_phys == 0 && probe.version == 0,
          "an early probe failure reports no stale identification data");
    sim->force_id = APPLE_HVXFER_ID;

    sim_free(sim);
}

static void test_name_rules(void)
{
    check(apple_hvxfer_name_ok("AppleSerial.sys", 15), "plain basename");
    check(apple_hvxfer_name_ok("a", 1), "single character");
    check(apple_hvxfer_name_ok("pkg-1.0_final+2.cab", 19), "punctuation set");
    check(!apple_hvxfer_name_ok("", 0), "empty name refused");
    check(!apple_hvxfer_name_ok(".hidden", 7), "leading dot refused");
    check(!apple_hvxfer_name_ok("..", 2), "dotdot refused");
    check(!apple_hvxfer_name_ok("-rf", 3), "leading dash refused");
    check(!apple_hvxfer_name_ok("a/b", 3), "forward slash refused");
    check(!apple_hvxfer_name_ok("a\\b", 3), "backslash refused");
    check(!apple_hvxfer_name_ok("a b", 3), "space refused");
    check(!apple_hvxfer_name_ok("a\x01z", 3), "control character refused");

    /* 63 usable characters plus the NUL the fixed-width field needs. */
    {
        char buf[APPLE_HVXFER_NAME_SIZE + 2];
        memset(buf, 'a', sizeof(buf));
        check(apple_hvxfer_name_ok(buf, APPLE_HVXFER_NAME_SIZE - 1),
              "63 characters accepted");
        check(!apple_hvxfer_name_ok(buf, APPLE_HVXFER_NAME_SIZE),
              "64 characters refused (no room for the terminator)");
    }
}

static void test_window_size(void)
{
    check(apple_hvxfer_window_size(0) == APPLE_HVXFER_DEFAULT_WINDOW,
          "zero means the default");
    check(apple_hvxfer_window_size(0x100000) == 0x100000, "exact multiple kept");
    check(apple_hvxfer_window_size(1) == APPLE_HVXFER_PAGE_SIZE,
          "rounded UP, never to zero");
    check(apple_hvxfer_window_size(0x4001) == 0x8000, "rounded up to granule");
    check(apple_hvxfer_window_size(0xffffffffu) == APPLE_HVXFER_MAX_WINDOW,
          "capped at the EL2 maximum");
    check(apple_hvxfer_window_size(APPLE_HVXFER_MAX_WINDOW) ==
              APPLE_HVXFER_MAX_WINDOW,
          "the cap itself is accepted");
    /* The rounding must never produce something EL2 refuses. */
    {
        uint32_t probes[] = {1u,       0x3fffu,  0x4000u,  0x4001u,
                             0x100000u, 0x3ffffffu, 0x4000000u, 0xfffffffeu};
        size_t i;
        for (i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
            uint32_t v = apple_hvxfer_window_size(probes[i]);
            check(v != 0 && (v & (APPLE_HVXFER_PAGE_SIZE - 1)) == 0 &&
                      v <= APPLE_HVXFER_MAX_WINDOW,
                  "normalised size is always EL2-acceptable");
        }
    }
}

/*
 * Windows' page granule is 4 KiB and EL2's is 16 KiB, so a contiguous
 * allocation is only 4 KiB aligned. The window must be placed at the first
 * 16 KiB aligned PHYSICAL address inside it -- aligning the virtual address
 * would be wrong, because VA and PA are congruent only modulo 4 KiB, and the
 * resulting bug would be a window EL2 refuses or, worse, silently shifts.
 */
static void test_align_window(void)
{
    uint32_t off = 0xdeadu;
    uint32_t size = 0xbeefu;

    check(apple_hvxfer_align_window(0x40000000ULL, 0x104000u, 0x100000u, &off,
                                    &size),
          "already aligned allocation");
    check(off == 0 && size == 0x100000u, "aligned allocation needs no shift");

    check(apple_hvxfer_align_window(0x40001000ULL, 0x104000u, 0x100000u, &off,
                                    &size),
          "4 KiB misaligned allocation");
    check(off == 0x3000u, "shifted to the next 16 KiB boundary");
    check(((0x40001000ULL + off) & (APPLE_HVXFER_PAGE_SIZE - 1)) == 0,
          "the resulting physical address is 16 KiB aligned");
    check(size == 0x100000u, "the full window still fits inside the slack");

    /* Worst case: 0x4000-4 bytes of shift still fits in one page of slack. */
    check(apple_hvxfer_align_window(0x40003000ULL, 0x100000u + 0x4000u,
                                    0x100000u, &off, &size),
          "worst-case misalignment still fits");
    check(off == 0x1000u, "worst-case shift");

    check(!apple_hvxfer_align_window(0x40001000ULL, 0x100000u, 0x100000u, &off,
                                     &size),
          "no slack means refusal, not a short window");
    check(off == 0 && size == 0, "refusal clears the outputs");
    check(!apple_hvxfer_align_window(0x40000000ULL, 0x104000u, 0x1000u, &off,
                                     &size),
          "a non-granule window size is refused");
    check(APPLE_HVXFER_ALIGN_SLACK == APPLE_HVXFER_PAGE_SIZE,
          "the documented slack is one granule");
}

static apple_hvxfer_request_t make_request(uint32_t cmd, uint32_t tag,
                                           uint32_t off, uint32_t len,
                                           const char *name)
{
    apple_hvxfer_request_t req;

    memset(&req, 0, sizeof(req));
    req.cmd = cmd;
    req.tag = tag;
    req.off = off;
    req.len = len;
    if (name != NULL) {
        req.set_name = true;
        /* Callers here always pass something that fits; the driver forces the
         * terminator itself. */
        check(strlen(name) < APPLE_HVXFER_NAME_SIZE, "test name fits");
        memcpy(req.name, name, strlen(name));
    }
    return req;
}

static void test_check(void)
{
    apple_hvxfer_request_t req;

    req = make_request(APPLE_HVXFER_CMD_PING, 0, 0, 0, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) == APPLE_HVXFER_CHECK_OK,
          "PING needs no window");

    req = make_request(APPLE_HVXFER_CMD_OPEN, 0, 0, 0, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_NAME_MISSING,
          "OPEN without a name is refused locally");

    req = make_request(APPLE_HVXFER_CMD_OPEN, 0, 0, 0, "../escape");
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_NAME,
          "a name the host would refuse is refused locally");

    req = make_request(APPLE_HVXFER_CMD_GET, 0, 0, 0, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_RANGE,
          "zero-length transfer refused");

    req = make_request(APPLE_HVXFER_CMD_GET, 0, 0x1000, 1, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_RANGE,
          "offset at the end of the window refused");

    req = make_request(APPLE_HVXFER_CMD_GET, 0, 0x800, 0x801, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_RANGE,
          "length running past the window refused");

    /* The overflow form: off + len wraps, so a naive check would pass it. */
    req = make_request(APPLE_HVXFER_CMD_GET, 0, 0xfffff000u, 0x2000u, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_RANGE,
          "off + len overflow refused");

    req = make_request(APPLE_HVXFER_CMD_GET, 0, 0, 0x1000, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x800) ==
              APPLE_HVXFER_CHECK_BAD_RANGE,
          "length beyond MAX_XFER refused");
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) == APPLE_HVXFER_CHECK_OK,
          "exactly the whole window accepted");

    req = make_request(APPLE_HVXFER_CMD_SET_WINDOW, 0, 0, 0, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_CMD,
          "SET_WINDOW is not a request-level command");

    req = make_request(99, 0, 0, 0, NULL);
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_CMD,
          "unknown command refused locally");

    /* A Name field with no terminator anywhere. */
    memset(&req, 0, sizeof(req));
    req.cmd = APPLE_HVXFER_CMD_OPEN;
    req.set_name = true;
    memset(req.name, 'a', sizeof(req.name));
    check(apple_hvxfer_check(&req, 0x1000, 0x1000) ==
              APPLE_HVXFER_CHECK_BAD_NAME,
          "an unterminated name is refused");
}

/*
 * The register write order is the protocol. m1n1 executes on the CMD store,
 * so anything CMD depends on must already be there, and CMD must be the last
 * write of the sequence.
 */
static void test_issue_order(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    size_t i;
    size_t cmd_index = (size_t)-1;
    size_t name_writes = 0;
    int saw_tag = 0, saw_off = 0, saw_len = 0;

    sim->host.published_len = 16;
    memcpy(sim->host.published_name, "blob", 5);

    req = make_request(APPLE_HVXFER_CMD_OPEN, 7, 0, 0, "blob");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "OPEN succeeded");

    for (i = 0; i < sim->accesses; i++) {
        const sim_access_t *a = &sim->access[i];

        if (!a->write)
            continue;
        if (a->offset >= APPLE_HVXFER_REG_NAME &&
            a->offset < APPLE_HVXFER_REG_NAME + APPLE_HVXFER_NAME_SIZE) {
            check(cmd_index == (size_t)-1, "NAME is written before CMD");
            name_writes++;
        } else if (a->offset == APPLE_HVXFER_REG_TAG) {
            check(cmd_index == (size_t)-1, "TAG is written before CMD");
            saw_tag = 1;
        } else if (a->offset == APPLE_HVXFER_REG_OFF) {
            check(cmd_index == (size_t)-1, "OFF is written before CMD");
            saw_off = 1;
        } else if (a->offset == APPLE_HVXFER_REG_LEN) {
            check(cmd_index == (size_t)-1, "LEN is written before CMD");
            saw_len = 1;
        } else if (a->offset == APPLE_HVXFER_REG_CMD) {
            check(cmd_index == (size_t)-1, "CMD is written exactly once");
            cmd_index = i;
        } else {
            check(0, "no unexpected register is written");
        }
    }
    check(saw_tag && saw_off && saw_len, "TAG, OFF and LEN are all written");
    check(name_writes == APPLE_HVXFER_NAME_SIZE / 4u,
          "the whole NAME field is written as 16 word stores");
    check(cmd_index != (size_t)-1, "CMD was written");

    /* Everything after CMD must be a read, and it must include the four
     * completion registers. */
    {
        int saw_status = 0, saw_result = 0, saw_seq = 0, saw_errors = 0;

        for (i = cmd_index + 1; i < sim->accesses; i++) {
            check(!sim->access[i].write, "nothing is written after CMD");
            if (sim->access[i].offset == APPLE_HVXFER_REG_STATUS)
                saw_status = 1;
            if (sim->access[i].offset == APPLE_HVXFER_REG_RESULT)
                saw_result = 1;
            if (sim->access[i].offset == APPLE_HVXFER_REG_SEQ)
                saw_seq = 1;
            if (sim->access[i].offset == APPLE_HVXFER_REG_ERRORS)
                saw_errors = 1;
        }
        check(saw_status && saw_result && saw_seq && saw_errors,
              "the completion block is read back");
    }

    check(memcmp(sim->name, "blob", 5) == 0, "NAME landed as ASCII");
    for (i = 5; i < APPLE_HVXFER_NAME_SIZE; i++)
        check(sim->name[i] == 0, "NAME is NUL padded to the full width");

    check(sim->fatal == 0, "no refusable access");
    sim_free(sim);
}

/* A second OPEN must fully overwrite the previous name, not leave a tail. */
static void test_name_overwrite(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    size_t i;

    memcpy(sim->host.published_name, "averylongpublishedname", 23);
    sim->host.published_len = 4;

    req = make_request(APPLE_HVXFER_CMD_OPEN, 1, 0, 0, "averylongpublishedname");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "long name opened");

    memcpy(sim->host.published_name, "ab", 3);
    req = make_request(APPLE_HVXFER_CMD_OPEN, 1, 0, 0, "ab");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "short name opened");
    check(memcmp(sim->name, "ab", 3) == 0, "short name landed");
    for (i = 3; i < APPLE_HVXFER_NAME_SIZE; i++)
        check(sim->name[i] == 0, "no tail of the previous name survives");

    check(sim->fatal == 0, "no refusable access");
    sim_free(sim);
}

static void test_set_window(void)
{
    sim_t *sim = sim_new();
    int32_t status;

    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                     SIM_GUEST_SIZE);
    check(status == APPLE_HVXFER_ST_OK, "a valid guest window binds");
    check(sim->win == SIM_GUEST_WIN && sim->win_size == SIM_GUEST_SIZE,
          "EL2 bound the requested range");
    check(sim_read_reg(sim, APPLE_HVXFER_REG_MAX_XFER) == SIM_GUEST_SIZE,
          "MAX_XFER follows the bound window");

    /* EL2 refuses anything that is not 16 KiB aligned. */
    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN + 0x1000,
                                     SIM_GUEST_SIZE);
    check(status == APPLE_HVXFER_ST_FAULT, "a misaligned window is refused");

    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN, 0x1000);
    check(status == APPLE_HVXFER_ST_FAULT, "a non-granule size is refused");

    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN, 0);
    check(status == APPLE_HVXFER_ST_FAULT, "a zero size is refused");

    /* Outside DRAM: this is the check that stops a bulk write being aimed at
     * an MMIO aperture, so it matters that the guest handles the refusal. */
    status = apple_hvxfer_set_window(&sim_ops, sim, 0x200000000ULL, 0x4000);
    check(status == APPLE_HVXFER_ST_FAULT, "a non-DRAM window is refused");

    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                     APPLE_HVXFER_MAX_WINDOW + 0x4000u);
    check(status == APPLE_HVXFER_ST_FAULT, "an over-cap window is refused");

    /* A refusal must leave the previously bound window untouched. */
    check(sim->win == SIM_GUEST_WIN && sim->win_size == SIM_GUEST_SIZE,
          "a refused SET_WINDOW does not disturb the active window");

    apple_hvxfer_reset_window(&sim_ops, sim);
    check(sim->win == SIM_OWN_WIN && sim->win_size == SIM_OWN_SIZE,
          "RESET_WINDOW returns to m1n1's own window");

    check(sim->fatal == 0, "no refusable access");
    sim_free(sim);
}

/*
 * The read-back check in apple_hvxfer_set_window() exists because every later
 * GET/PUT is aimed at whatever EL2 thinks the window is. Simulate a host that
 * reports a different range than it was asked for and confirm the driver
 * treats it as a refusal rather than transferring into memory it does not own.
 */
static void test_set_window_readback(void)
{
    sim_t *sim = sim_new();
    int32_t status;

    /* Bind normally, then corrupt what WIN_* reports. */
    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                     SIM_GUEST_SIZE);
    check(status == APPLE_HVXFER_ST_OK, "baseline bind");

    sim->lie_win_offset = APPLE_HVXFER_PAGE_SIZE;
    status = apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                     SIM_GUEST_SIZE);
    check(status == APPLE_HVXFER_ST_FAULT,
          "a window bound somewhere else is treated as a refusal");

    /*
     * And -- the part that matters -- EL2 must no longer be bound to the
     * guest buffer. This failure is the ONE case where the SET_WINDOW command
     * itself succeeded, so `dev->win = pa` already ran inside EL2. The caller
     * treats any non-zero return as "free your buffer", so if the read-back
     * failure did not unbind, the hypervisor would be left holding the
     * physical address of memory Windows is about to reuse. Asserting only the
     * return value would not catch that; this asserts the state.
     */
    check(sim->win == SIM_OWN_WIN && sim->win_size == SIM_OWN_SIZE,
          "a read-back failure unbinds the guest buffer before returning");
    check(sim->fatal == 0, "no refusable access");

    sim_free(sim);
}

static void fill_pattern(unsigned char *buf, uint32_t len, unsigned seed)
{
    uint32_t i;
    unsigned state = seed;

    for (i = 0; i < len; i++) {
        state = state * 1103515245u + 12345u;
        buf[i] = (unsigned char)((state >> 16) & 0xffu);
    }
}

/*
 * The whole point of the channel, end to end: pull a blob bigger than the
 * window, one GET per window, and diff every byte. A window offset bug, an
 * EOF bug or an off-by-one in the length arithmetic all show up here as a
 * mismatch rather than as a status code that looks fine.
 */
static void test_roundtrip_get(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    unsigned char *received;
    uint32_t total = 0;
    uint32_t chunks = 0;
    const uint32_t blob_len = 300000u;

    fill_pattern(sim->host.published, blob_len, 0x5eed);
    sim->host.published_len = blob_len;
    memcpy(sim->host.published_name, "AppleSerial.sys", 16);

    check(apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                  SIM_GUEST_SIZE) == APPLE_HVXFER_ST_OK,
          "window bound");

    received = calloc(1, blob_len + 1u);
    check(received != NULL, "receive buffer");

    req = make_request(APPLE_HVXFER_CMD_OPEN, 1, 0, 0, "AppleSerial.sys");
    check(apple_hvxfer_check(&req, SIM_GUEST_SIZE, SIM_GUEST_SIZE) ==
              APPLE_HVXFER_CHECK_OK,
          "OPEN passes local validation");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "OPEN succeeded");
    check(done.result == blob_len, "OPEN reports the total length");

    for (;;) {
        req = make_request(APPLE_HVXFER_CMD_GET, 1, 0, SIM_GUEST_SIZE, NULL);
        check(apple_hvxfer_check(&req, SIM_GUEST_SIZE, SIM_GUEST_SIZE) ==
                  APPLE_HVXFER_CHECK_OK,
              "GET passes local validation");
        apple_hvxfer_issue(&sim_ops, sim, &req, &done);
        check(done.status == APPLE_HVXFER_ST_OK, "GET succeeded");
        if (done.result == 0)
            break; /* EOF */
        check(total + done.result <= blob_len, "GET never overruns the blob");
        memcpy(received + total, sim_ptr(sim, SIM_GUEST_WIN), done.result);
        total += done.result;
        chunks++;
        check(chunks < 64, "GET loop terminates");
    }

    check(total == blob_len, "every byte arrived");
    check(memcmp(received, sim->host.published, blob_len) == 0,
          "every byte arrived intact");
    /* 300000 / 262144 = 2 chunks: the second is short, which is the case an
     * off-by-one would break. */
    check(chunks == 2, "the transfer took the expected number of windows");

    req = make_request(APPLE_HVXFER_CMD_CLOSE, 1, 0, 0, NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "CLOSE succeeded");
    check(done.result == blob_len, "CLOSE reports the total");

    check(sim->errors == 0, "no command failed");
    check(sim->fatal == 0, "no refusable access");
    free(received);
    sim_free(sim);
}

static void test_roundtrip_put(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    unsigned char *source;
    uint32_t sent = 0;
    const uint32_t blob_len = 200000u;

    source = calloc(1, blob_len);
    check(source != NULL, "source buffer");
    fill_pattern(source, blob_len, 0xc0ffee);

    check(apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                  SIM_GUEST_SIZE) == APPLE_HVXFER_ST_OK,
          "window bound");

    /* TAG bit 31 at OPEN is what selects guest->host. */
    req = make_request(APPLE_HVXFER_CMD_OPEN, APPLE_HVXFER_TAG_WRITE | 2u, 0, 0,
                       "capture.bin");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "write-mode OPEN succeeded");

    while (sent < blob_len) {
        uint32_t chunk = blob_len - sent;

        if (chunk > SIM_GUEST_SIZE)
            chunk = SIM_GUEST_SIZE;
        memcpy(sim_ptr(sim, SIM_GUEST_WIN), source + sent, chunk);
        req = make_request(APPLE_HVXFER_CMD_PUT, APPLE_HVXFER_TAG_WRITE | 2u, 0,
                           chunk, NULL);
        check(apple_hvxfer_check(&req, SIM_GUEST_SIZE, SIM_GUEST_SIZE) ==
                  APPLE_HVXFER_CHECK_OK,
              "PUT passes local validation");
        apple_hvxfer_issue(&sim_ops, sim, &req, &done);
        check(done.status == APPLE_HVXFER_ST_OK, "PUT succeeded");
        check(done.result == chunk, "PUT moved the whole chunk");
        sent += chunk;
    }

    /* Only CLOSE commits the file on the host; before that it is a .part. */
    check(!sim->host.inbox_committed, "the inbox file is not committed early");
    req = make_request(APPLE_HVXFER_CMD_CLOSE, APPLE_HVXFER_TAG_WRITE | 2u, 0, 0,
                       NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "CLOSE succeeded");
    check(sim->host.inbox_committed, "CLOSE commits the inbox file");
    check(done.result == blob_len, "CLOSE reports the total written");
    check(sim->host.inbox_len == blob_len, "the host received every byte");
    check(memcmp(sim->host.inbox, source, blob_len) == 0,
          "the host received every byte intact");

    check(sim->fatal == 0, "no refusable access");
    free(source);
    sim_free(sim);
}

/* A transfer aimed at the middle of the window must land in the middle of the
 * window: EL2 adds OFF to the window base itself, so a driver that also added
 * it would double-count. */
static void test_offset_within_window(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    unsigned char *win;
    const uint32_t off = 0x8000u;
    const uint32_t len = 0x1000u;

    fill_pattern(sim->host.published, len, 0x1234);
    sim->host.published_len = len;
    memcpy(sim->host.published_name, "chunk", 6);

    check(apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                  SIM_GUEST_SIZE) == APPLE_HVXFER_ST_OK,
          "window bound");
    win = sim_ptr(sim, SIM_GUEST_WIN);
    memset(win, 0xa5, SIM_GUEST_SIZE);

    req = make_request(APPLE_HVXFER_CMD_OPEN, 3, 0, 0, "chunk");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "OPEN succeeded");

    req = make_request(APPLE_HVXFER_CMD_GET, 3, off, len, NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "offset GET succeeded");
    check(done.result == len, "offset GET moved the whole chunk");
    check(memcmp(win + off, sim->host.published, len) == 0,
          "the data landed at OFF, not at 0");
    check(win[off - 1] == 0xa5 && win[off + len] == 0xa5,
          "nothing outside the requested range was touched");

    check(sim->fatal == 0, "no refusable access");
    sim_free(sim);
}

static void test_error_paths(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    uint32_t errors_before;
    uint32_t seq_before;

    check(apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                  SIM_GUEST_SIZE) == APPLE_HVXFER_ST_OK,
          "window bound");
    memcpy(sim->host.published_name, "known", 6);
    sim->host.published_len = 8;

    /* GET on a stream that was never opened. */
    req = make_request(APPLE_HVXFER_CMD_GET, 5, 0, 0x1000, NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_INVAL, "GET without OPEN is INVAL");
    check(done.result == 0, "a failed command reports no bytes moved");

    /* A name the operator never published. */
    req = make_request(APPLE_HVXFER_CMD_OPEN, 5, 0, 0, "unknown");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_NODEV, "unpublished blob is NODEV");

    /* A range EL2 itself refuses, bypassing the local check so the device's
     * own guard is what is being tested. */
    errors_before = sim->errors;
    seq_before = sim->seq;
    req = make_request(APPLE_HVXFER_CMD_GET, 5, SIM_GUEST_SIZE, 0x1000, NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_RANGE, "EL2 refuses an out-of-range GET");
    check(sim->errors == errors_before + 1, "ERRORS counts the refusal");
    check(sim->seq == seq_before, "SEQ only advances on success");
    check(done.errors == sim->errors && done.seq == sim->seq,
          "the completion reports the device counters");

    /* An unknown command. */
    req.cmd = 42;
    req.len = 0;
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_BADCMD, "unknown command is BADCMD");

    /* A name the host's sanitiser refuses. The local check catches these
     * first in the driver, but the device must still answer safely if one
     * ever gets through. */
    memset(&req, 0, sizeof(req));
    req.cmd = APPLE_HVXFER_CMD_OPEN;
    req.tag = 5;
    req.set_name = true;
    memcpy(req.name, "../../etc", 9);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_INVAL, "a traversal name is refused");
    check(sim->host.refused_names == 1, "the host refused it, not the guest");

    check(sim->fatal == 0, "no refusable access");
    sim_free(sim);
}

/* Reopening the same tag is how a retry after a crashed transfer works: the
 * host drops the stale stream rather than appending to it. */
static void test_reopen_resets_stream(void)
{
    sim_t *sim = sim_new();
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;

    check(apple_hvxfer_set_window(&sim_ops, sim, SIM_GUEST_WIN,
                                  SIM_GUEST_SIZE) == APPLE_HVXFER_ST_OK,
          "window bound");
    fill_pattern(sim->host.published, 4096, 7);
    sim->host.published_len = 4096;
    memcpy(sim->host.published_name, "retry", 6);

    req = make_request(APPLE_HVXFER_CMD_OPEN, 9, 0, 0, "retry");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "first OPEN");

    req = make_request(APPLE_HVXFER_CMD_GET, 9, 0, 1024, NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.result == 1024, "partial GET");

    /* ...guest crashes here, and the retry reopens the same tag. */
    req = make_request(APPLE_HVXFER_CMD_OPEN, 9, 0, 0, "retry");
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.status == APPLE_HVXFER_ST_OK, "reopen after a partial read");
    check(done.result == 4096, "reopen reports the full length again");

    req = make_request(APPLE_HVXFER_CMD_GET, 9, 0, 4096, NULL);
    apple_hvxfer_issue(&sim_ops, sim, &req, &done);
    check(done.result == 4096, "the retry starts from the beginning");
    check(memcmp(sim_ptr(sim, SIM_GUEST_WIN), sim->host.published, 4096) == 0,
          "the retry delivers the whole blob");

    check(sim->fatal == 0, "no refusable access");
    sim_free(sim);
}

static void test_status_names(void)
{
    check(strcmp(apple_hvxfer_status_name(APPLE_HVXFER_ST_OK), "OK") == 0,
          "OK name");
    check(strcmp(apple_hvxfer_status_name(APPLE_HVXFER_ST_FAULT), "FAULT") == 0,
          "FAULT name");
    check(strcmp(apple_hvxfer_status_name(-99), "UNKNOWN") == 0,
          "unknown status name");
}

int main(void)
{
    test_abi();
    test_probe();
    test_name_rules();
    test_window_size();
    test_align_window();
    test_check();
    test_issue_order();
    test_name_overwrite();
    test_set_window();
    test_set_window_readback();
    test_roundtrip_get();
    test_roundtrip_put();
    test_offset_within_window();
    test_error_paths();
    test_reopen_resets_stream();
    test_status_names();
    printf("apple-hvxfer: hv_xfer guest contract passed\n");
    return 0;
}
