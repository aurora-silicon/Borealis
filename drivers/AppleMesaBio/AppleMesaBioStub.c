/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioStub.c — the no-hardware backend.
 *
 * This is not a mock in the testing sense; it is the bring-up sensor. With it
 * loaded, Windows Hello can be enrolled and used end to end — Settings shows
 * "Fingerprint recognition (Windows Hello)", enrollment walks its touch count,
 * the logon credential provider unlocks, and NGC will mint Hello-backed keys —
 * all without a booted SEP. That matters because it separates two failure
 * domains that are otherwise impossible to tell apart: "our WBF plumbing is
 * wrong" and "the SEP said no".
 *
 * Portable C11, no NT dependency, exercised by tests/AppleMesaBioCoreTests.c.
 */

#include "AppleMesaBioBackend.h"

#include <string.h>

#define STUB_DEFAULT_LATENCY_MS   250u
#define STUB_DEFAULT_ENROLL_TOUCH MESA_BIO_ENROLL_CAPTURES
#define STUB_LOCKOUT_MS           30000u

static mesa_bio_stub_t *stub_of(void *self)
{
    return (mesa_bio_stub_t *)self;
}

static void stub_log(mesa_bio_stub_t *s, const char *msg)
{
    if (s->base.host != NULL && s->base.host->log != NULL)
        s->base.host->log(s->base.host_ctx, msg);
}

static int stub_init(void *self, const mesa_bio_host_ops_t *host, void *host_ctx)
{
    mesa_bio_stub_t *s = stub_of(self);

    if (host == NULL || host->complete == NULL || host->arm_timer == NULL)
        return MESA_BIO_EINVAL;

    s->base.host     = host;
    s->base.host_ctx = host_ctx;
    s->state         = MESA_BIO_SENSOR_READY;
    stub_log(s, "stub backend ready (no SEP; simulated sensor)");
    return MESA_BIO_OK;
}

static void stub_release(void *self)
{
    mesa_bio_stub_t *s = stub_of(self);

    s->armed = 0;
    s->state = MESA_BIO_SENSOR_FAILURE;
}

static int stub_reset(void *self)
{
    mesa_bio_stub_t *s = stub_of(self);

    s->armed           = 0;
    s->state           = MESA_BIO_SENSOR_READY;
    s->enroll_progress = 0;
    return MESA_BIO_OK;
}

static int stub_status(void *self, mesa_bio_sensor_state_t *out)
{
    mesa_bio_stub_t *s = stub_of(self);

    if (out == NULL)
        return MESA_BIO_EINVAL;
    *out = s->state;
    return MESA_BIO_OK;
}

static int stub_begin_capture(void *self, mesa_bio_purpose_t purpose,
                              uint8_t faction, uint8_t slot)
{
    mesa_bio_stub_t *s = stub_of(self);

    if (s->armed)
        return MESA_BIO_EBUSY;
    if (s->state == MESA_BIO_SENSOR_LOCKED_OUT && purpose != MESA_BIO_PURPOSE_ENROLL)
        return MESA_BIO_EBUSY;
    if (purpose == MESA_BIO_PURPOSE_ENROLL && slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EINVAL;

    s->purpose = purpose;
    if (purpose == MESA_BIO_PURPOSE_ENROLL) {
        if (s->enroll_slot != slot || s->enroll_faction != faction)
            s->enroll_progress = 0;      /* a different slot: fresh session */
        s->enroll_faction = faction;
        s->enroll_slot    = slot;
    }
    s->armed = 1;
    s->state = MESA_BIO_SENSOR_BUSY;
    return s->base.host->arm_timer(s->base.host_ctx, s->sim_latency_ms);
}

static int stub_cancel(void *self)
{
    mesa_bio_stub_t *s = stub_of(self);

    if (!s->armed)
        return MESA_BIO_OK;
    s->armed = 0;
    s->state = MESA_BIO_SENSOR_READY;
    if (s->base.host->cancel_timer != NULL)
        s->base.host->cancel_timer(s->base.host_ctx);
    return MESA_BIO_OK;
}

static int stub_indicator(void *self, int on)
{
    (void)self;
    (void)on;
    return MESA_BIO_OK;   /* Touch ID has no driver-controlled indicator */
}

/*
 * Finger-detect. A real sensor arms a low-power detector that interrupts on
 * touch; the stub just remembers that it was asked, and reports whatever
 * mesa_bio_stub_set_finger_on() says.
 */
static int stub_set_presence(void *self, int enable)
{
    mesa_bio_stub_t *s = stub_of(self);

    s->presence_armed = enable ? 1 : 0;

    /*
     * Forget any finger on either edge of arming. While the detector was off we
     * had no knowledge, so the honest starting state is "no finger" — and it
     * means a finger already resting on the sensor when detect is armed does not
     * immediately fire a wake nobody asked for. The next real touch is an edge
     * and reports normally.
     */
    s->finger_on = 0;
    return MESA_BIO_OK;
}

void mesa_bio_stub_set_finger_on(mesa_bio_stub_t *s, int finger_on)
{
    int was_on;

    if (s == NULL)
        return;

    was_on = s->finger_on;
    s->finger_on = finger_on ? 1 : 0;

    /* Edge-triggered, not level: re-reporting a finger that is already down
     * would wake the machine repeatedly for one touch. */
    if (s->presence_armed && s->finger_on != was_on &&
        s->base.host != NULL && s->base.host->presence != NULL)
        s->base.host->presence(s->base.host_ctx, s->finger_on);
}

static int stub_delete_all(void *self, uint8_t faction)
{
    mesa_bio_stub_t *s = stub_of(self);
    uint8_t          i;

    (void)faction;
    for (i = 0; i < MESA_BIO_MAX_SLOTS; i++)
        s->slot_used[i] = 0;
    s->enroll_progress = 0;
    return MESA_BIO_OK;
}

static int stub_commit_slot(void *self, uint8_t faction, uint8_t slot)
{
    mesa_bio_stub_t *s = stub_of(self);

    (void)faction;
    if (slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EINVAL;
    s->slot_used[slot] = 1;
    s->enroll_progress = 0;
    return MESA_BIO_OK;
}

static int stub_delete_slot(void *self, uint8_t faction, uint8_t slot)
{
    mesa_bio_stub_t *s = stub_of(self);

    (void)faction;
    if (slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EINVAL;
    if (!s->slot_used[slot])
        return MESA_BIO_ENOENT;
    s->slot_used[slot] = 0;
    return MESA_BIO_OK;
}

static int stub_list_slots(void *self, uint8_t faction, uint8_t *out, size_t *count)
{
    mesa_bio_stub_t *s = stub_of(self);
    size_t           cap;
    size_t           n = 0;
    uint8_t          i;

    (void)faction;
    if (out == NULL || count == NULL)
        return MESA_BIO_EINVAL;

    cap = *count;
    for (i = 0; i < MESA_BIO_MAX_SLOTS; i++) {
        if (!s->slot_used[i])
            continue;
        if (n >= cap)
            return MESA_BIO_ENOSPC;
        out[n++] = i;
    }
    *count = n;
    return MESA_BIO_OK;
}

/*
 * The simulated finger landing. Everything interesting about the stub is here.
 */
static void stub_tick(void *self)
{
    mesa_bio_stub_t   *s = stub_of(self);
    mesa_bio_result_t  r;

    if (!s->armed)
        return;                       /* cancelled between arm and expiry */
    s->armed = 0;
    s->state = MESA_BIO_SENSOR_READY;

    memset(&r, 0, sizeof(r));
    s->sequence++;
    r.sequence      = s->sequence;
    r.verdict       = s->sim_verdict;
    r.reject_detail = s->sim_reject;
    r.captures_left = MESA_BIO_CAPTURES_UNKNOWN;
    r.slot          = MESA_BIO_SLOT_NONE;
    r.faction       = s->sim_faction;

    if (s->purpose == MESA_BIO_PURPOSE_ENROLL) {
        r.faction = s->enroll_faction;
        r.slot    = s->enroll_slot;
        if (s->sim_verdict == MESA_BIO_VERDICT_MATCH) {
            /* MATCH during enrollment means "this sub-capture was usable". */
            s->enroll_progress++;
            if (s->enroll_progress >= s->sim_enroll_touches)
                r.captures_left = 0;
            else
                r.captures_left = s->sim_enroll_touches - s->enroll_progress;
        } else {
            r.captures_left = s->sim_enroll_touches - s->enroll_progress;
        }
    } else if (s->sim_verdict == MESA_BIO_VERDICT_MATCH) {
        /*
         * Refuse to "match" a slot that was never committed. Without this the
         * stub would happily unlock against an index entry the enclave side
         * knows nothing about, which is precisely the class of bug the stub
         * exists to catch in the adapters.
         */
        if (s->sim_slot < MESA_BIO_MAX_SLOTS && s->slot_used[s->sim_slot]) {
            r.slot = s->sim_slot;
        } else {
            r.verdict       = MESA_BIO_VERDICT_NO_MATCH;
            r.reject_detail = MESA_BIO_REJECT_NONE;
        }
    }

    if (r.verdict == MESA_BIO_VERDICT_LOCKOUT) {
        s->state      = MESA_BIO_SENSOR_LOCKED_OUT;
        r.lockout_ms  = STUB_LOCKOUT_MS;
    }

    s->base.host->complete(s->base.host_ctx, &r);
}

static const mesa_bio_backend_ops_t g_stub_ops = {
    "stub",
    stub_init,
    stub_release,
    stub_reset,
    stub_status,
    stub_begin_capture,
    stub_cancel,
    stub_indicator,
    stub_set_presence,
    stub_commit_slot,
    stub_delete_slot,
    stub_delete_all,
    stub_list_slots,
    stub_tick
};

void mesa_bio_stub_construct(mesa_bio_stub_t *s)
{
    if (s == NULL)
        return;

    memset(s, 0, sizeof(*s));
    s->base.ops          = &g_stub_ops;
    s->state             = MESA_BIO_SENSOR_NOT_CALIBRATED;  /* until init() */
    s->sim_verdict       = MESA_BIO_VERDICT_MATCH;
    s->sim_slot          = 0;
    s->sim_faction       = MESA_BIO_FACTION_DEFAULT;
    s->sim_reject        = MESA_BIO_REJECT_NONE;
    s->sim_latency_ms    = STUB_DEFAULT_LATENCY_MS;
    s->sim_enroll_touches = STUB_DEFAULT_ENROLL_TOUCH;
    s->enroll_slot       = MESA_BIO_SLOT_NONE;
    s->enroll_faction    = MESA_BIO_FACTION_DEFAULT;
}

void mesa_bio_stub_set_finger(mesa_bio_stub_t *s, mesa_bio_verdict_t verdict,
                              uint8_t faction, uint8_t slot, uint8_t reject)
{
    if (s == NULL)
        return;
    s->sim_verdict = verdict;
    s->sim_faction = faction;
    s->sim_slot    = slot;
    s->sim_reject  = reject;
}

void mesa_bio_stub_set_latency(mesa_bio_stub_t *s, uint32_t ms)
{
    if (s == NULL)
        return;
    s->sim_latency_ms = ms;
}
