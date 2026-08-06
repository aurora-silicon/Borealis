/* SPDX-License-Identifier: MIT */
#include "AppleDisplaySwapCore.h"

#include <string.h>

uint64_t asi_disp_swap_flip_estimate(uint64_t submit_ns, uint64_t callback_ns)
{
    uint64_t delta;
    uint64_t correction;

    /* Asahi's KTIME_MIN branch: no recorded submission, no correction
     * (dcp.c:124-126). */
    if (submit_ns == 0 || callback_ns <= submit_ns)
        return callback_ns;

    delta = callback_ns - submit_ns;
    if (delta <= ASI_DISP_SWAP_SLACK_FLOOR_NS)
        return callback_ns; /* delta <= 500us -> flip = now */
    if (delta >= ASI_DISP_SWAP_SLACK_CEILING_NS)
        correction = ASI_DISP_SWAP_SLACK_MAX_CORRECTION_NS; /* now - 1000us */
    else
        correction = (delta - ASI_DISP_SWAP_SLACK_FLOOR_NS) / 2u;

    /* The correction is bounded by construction, but a flip cannot predate
     * the submission that caused it. */
    if (correction > callback_ns - submit_ns)
        correction = callback_ns - submit_ns;
    return callback_ns - correction;
}

int asi_disp_swap_tracker_init(struct asi_disp_swap_tracker *tracker,
                               uint64_t frame_period_ns)
{
    if (tracker == NULL || frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    memset(tracker, 0, sizeof(*tracker));
    tracker->frame_period_ns = frame_period_ns;
    return ASI_DISP_SWAP_OK;
}

static struct asi_disp_swap_record *find_record(
    struct asi_disp_swap_tracker *tracker, uint32_t swap_id)
{
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used != 0 &&
            tracker->records[i].swap_id == swap_id) {
            return &tracker->records[i];
        }
    }
    return NULL;
}

/* Reuse the oldest slot that has already reached a terminal outcome; never
 * evict a swap that is still pending, because forgetting a pending swap is
 * exactly the silent-never-completes failure this module exists to prevent. */
static struct asi_disp_swap_record *take_record(
    struct asi_disp_swap_tracker *tracker)
{
    struct asi_disp_swap_record *oldest = NULL;
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used == 0)
            return &tracker->records[i];
    }
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->outcome == ASI_DISP_SWAP_OUTCOME_PENDING)
            continue;
        if (oldest == NULL || record->submit_ns < oldest->submit_ns)
            oldest = record;
    }
    return oldest;
}

int asi_disp_swap_submitted(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id, uint64_t surface_token,
                            uint64_t submit_ns)
{
    struct asi_disp_swap_record *record;

    if (tracker == NULL || tracker->frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    /* A repeated id for a still-pending swap is a protocol violation, not a
     * resubmission: silently overwriting it would lose the first swap. */
    record = find_record(tracker, swap_id);
    if (record != NULL && record->outcome == ASI_DISP_SWAP_OUTCOME_PENDING)
        return ASI_DISP_SWAP_ERR_STATE;
    if (record == NULL) {
        record = take_record(tracker);
        if (record == NULL)
            return ASI_DISP_SWAP_ERR_FULL;
    }
    memset(record, 0, sizeof(*record));
    record->swap_id = swap_id;
    record->surface_token = surface_token;
    record->submit_ns = submit_ns;
    record->outcome = ASI_DISP_SWAP_OUTCOME_PENDING;
    record->used = 1;
    tracker->submitted_count++;
    return ASI_DISP_SWAP_OK;
}

/* Fold a measured flip into the phase estimate. Returns nothing: the phase is
 * advisory and a caller cannot act on the difference between "filtered" and
 * "resynced" beyond reading tracker->resync_count. */
static void update_phase(struct asi_disp_swap_tracker *tracker,
                         uint64_t flip_ns)
{
    uint64_t period = tracker->frame_period_ns;
    uint64_t predicted;
    uint64_t elapsed;
    uint64_t phases;
    uint64_t clamp;
    uint64_t magnitude;
    int ahead;

    if (tracker->phase_valid == 0) {
        tracker->phase_anchor_ns = flip_ns;
        tracker->phase_valid = 1;
        return;
    }
    if (flip_ns < tracker->phase_anchor_ns) {
        /* Time moved backwards relative to the anchor: a resume or a mode
         * change, never jitter. */
        tracker->phase_anchor_ns = flip_ns;
        tracker->resync_count++;
        return;
    }
    /*
     * A gap longer than the stale window means the anchor stopped being
     * evidence before this measurement arrived -- nothing was in flight, so
     * nothing kept the phase honest. Filtering a fresh measurement against a
     * stale anchor would drag the new, correct phase toward an old, wrong
     * one, so snap instead.
     *
     * This, a backwards jump, and an explicit reset are the ONLY ways a
     * discontinuity can be detected. It cannot be inferred from the size of
     * the phase error: the prediction below rounds to the nearest frame
     * boundary, so the error is bounded by half a frame by construction and a
     * one-frame slip is arithmetically indistinguishable from zero slip. A
     * caller that knows the phase broke -- modeset, resume, panel power
     * cycle -- must say so with asi_disp_swap_phase_reset.
     */
    if (flip_ns - tracker->phase_anchor_ns >
        period * ASI_DISP_SWAP_STALE_FRAMES) {
        tracker->phase_anchor_ns = flip_ns;
        tracker->resync_count++;
        return;
    }

    /* Predict the frame boundary nearest this measurement. */
    elapsed = flip_ns - tracker->phase_anchor_ns;
    phases = elapsed / period;
    predicted = tracker->phase_anchor_ns + phases * period;
    if (flip_ns - predicted > period / 2u) {
        phases++;
        predicted = tracker->phase_anchor_ns + phases * period;
    }

    if (flip_ns >= predicted) {
        magnitude = flip_ns - predicted;
        ahead = 1;
    } else {
        magnitude = predicted - flip_ns;
        ahead = 0;
    }

    /* Loop filter: apply a fraction of the error so the 0.5-2.5 ms of
     * callback slack does not become the timebase's jitter. The anchor moves
     * to the PREDICTED boundary plus that fraction, so it advances with time
     * -- an anchor that only ever absorbed corrections would stay pinned to
     * the first completion forever. */
    magnitude >>= ASI_DISP_SWAP_PHASE_GAIN_SHIFT;
    clamp = period / ASI_DISP_SWAP_PHASE_CLAMP_DIVISOR;
    if (magnitude > clamp)
        magnitude = clamp;
    if (ahead != 0)
        tracker->phase_anchor_ns = predicted + magnitude;
    else if (predicted > magnitude)
        tracker->phase_anchor_ns = predicted - magnitude;
    else
        tracker->phase_anchor_ns = predicted;
}

void asi_disp_swap_phase_reset(struct asi_disp_swap_tracker *tracker)
{
    if (tracker == NULL)
        return;
    if (tracker->phase_valid != 0)
        tracker->resync_count++;
    tracker->phase_valid = 0;
    tracker->phase_anchor_ns = 0;
    tracker->have_report = 0;
    tracker->last_report_ns = 0;
    tracker->last_completion_ns = 0;
}

int asi_disp_swap_completed(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id, uint64_t callback_ns,
                            uint64_t *flip_ns)
{
    struct asi_disp_swap_record *record;
    uint64_t estimate;

    if (tracker == NULL || tracker->frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;

    record = find_record(tracker, swap_id);
    if (record == NULL || record->outcome != ASI_DISP_SWAP_OUTCOME_PENDING) {
        /* A completion this driver has no submission for still proves scanout
         * moved on, so it must advance the retirement clock. Counted, because
         * a stream of these means the submission path and the callback path
         * disagree about swap ids. */
        tracker->unknown_completion_count++;
        estimate = callback_ns;
    } else {
        estimate = asi_disp_swap_flip_estimate(record->submit_ns, callback_ns);
        record->outcome = ASI_DISP_SWAP_OUTCOME_COMPLETED;
        record->flip_ns = estimate;
    }

    tracker->completion_generation++;
    tracker->completed_count++;
    tracker->last_completed_swap_id = swap_id;
    tracker->last_completion_ns = callback_ns;
    update_phase(tracker, estimate);
    if (flip_ns != NULL)
        *flip_ns = estimate;
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_abandoned(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id,
                            enum asi_disp_swap_abandon_reason reason)
{
    struct asi_disp_swap_record *record;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    record = find_record(tracker, swap_id);
    if (record == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    if (record->outcome != ASI_DISP_SWAP_OUTCOME_PENDING)
        return ASI_DISP_SWAP_ERR_STATE;
    record->outcome = ASI_DISP_SWAP_OUTCOME_ABANDONED;
    record->reason = (uint8_t)reason;
    tracker->abandoned_count++;
    /* Deliberately does NOT touch completion_generation: an abandoned swap
     * never reached the panel, so it displaced nothing and retires nothing. */
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_outcome(const struct asi_disp_swap_tracker *tracker,
                          uint32_t swap_id, enum asi_disp_swap_outcome *outcome,
                          enum asi_disp_swap_abandon_reason *reason)
{
    uint32_t i;

    if (tracker == NULL || outcome == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        const struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->used == 0 || record->swap_id != swap_id)
            continue;
        *outcome = (enum asi_disp_swap_outcome)record->outcome;
        if (reason != NULL)
            *reason = (enum asi_disp_swap_abandon_reason)record->reason;
        return ASI_DISP_SWAP_OK;
    }
    return ASI_DISP_SWAP_ERR_NOT_FOUND;
}

uint32_t asi_disp_swap_expire(struct asi_disp_swap_tracker *tracker,
                              uint64_t now_ns, uint64_t deadline_ns)
{
    uint32_t expired = 0;
    uint32_t i;

    if (tracker == NULL || deadline_ns == 0)
        return 0;
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->used == 0 ||
            record->outcome != ASI_DISP_SWAP_OUTCOME_PENDING) {
            continue;
        }
        if (now_ns < record->submit_ns ||
            now_ns - record->submit_ns < deadline_ns) {
            continue;
        }
        record->outcome = ASI_DISP_SWAP_OUTCOME_ABANDONED;
        record->reason = (uint8_t)ASI_DISP_SWAP_ABANDON_DEADLINE;
        tracker->abandoned_count++;
        expired++;
    }
    return expired;
}

static struct asi_disp_swap_surface *find_surface(
    struct asi_disp_swap_tracker *tracker, uint64_t token)
{
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used != 0 &&
            tracker->surfaces[i].token == token) {
            return &tracker->surfaces[i];
        }
    }
    return NULL;
}

int asi_disp_swap_surface_track(struct asi_disp_swap_tracker *tracker,
                                uint64_t surface_token)
{
    uint32_t i;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    if (find_surface(tracker, surface_token) != NULL)
        return ASI_DISP_SWAP_OK;
    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used == 0) {
            tracker->surfaces[i].token = surface_token;
            tracker->surfaces[i].displaced = 0;
            tracker->surfaces[i].displaced_generation = 0;
            tracker->surfaces[i].used = 1;
            return ASI_DISP_SWAP_OK;
        }
    }
    return ASI_DISP_SWAP_ERR_FULL;
}

int asi_disp_swap_surface_displaced(struct asi_disp_swap_tracker *tracker,
                                    uint64_t surface_token)
{
    struct asi_disp_swap_surface *surface;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    surface = find_surface(tracker, surface_token);
    if (surface == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    /* Re-displacing an already-displaced surface restarts its clock: the
     * surface went back on screen and came off again, so an older generation
     * no longer proves anything. */
    surface->displaced_generation = tracker->completion_generation;
    surface->displaced = 1;
    return ASI_DISP_SWAP_OK;
}

bool asi_disp_swap_surface_retired(const struct asi_disp_swap_tracker *tracker,
                                   uint64_t surface_token)
{
    uint32_t i;

    if (tracker == NULL)
        return false;
    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        const struct asi_disp_swap_surface *surface = &tracker->surfaces[i];

        if (surface->used == 0 || surface->token != surface_token)
            continue;
        if (surface->displaced == 0)
            return false;
        return tracker->completion_generation > surface->displaced_generation;
    }
    /* Unknown surface. "Not tracked" must never read as "safe to unmap". */
    return false;
}

int asi_disp_swap_surface_forget(struct asi_disp_swap_tracker *tracker,
                                 uint64_t surface_token)
{
    struct asi_disp_swap_surface *surface;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    surface = find_surface(tracker, surface_token);
    if (surface == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    memset(surface, 0, sizeof(*surface));
    return ASI_DISP_SWAP_OK;
}

void asi_disp_swap_set_completion_source(struct asi_disp_swap_tracker *tracker,
                                         bool present)
{
    if (tracker != NULL)
        tracker->has_completion_source = present ? 1u : 0u;
}

void asi_disp_swap_caps(const struct asi_disp_swap_tracker *tracker,
                        bool *has_completion,
                        enum asi_disp_swap_retirement *retirement)
{
    bool present = tracker != NULL && tracker->has_completion_source != 0;

    if (has_completion != NULL)
        *has_completion = present;
    if (retirement != NULL) {
        /* The pairing, enforced in one place so the two fields cannot be set
         * independently and drift. Generation retirement is only reportable
         * when something can actually advance the generation. */
        *retirement = present ? ASI_DISP_SWAP_RETIREMENT_GENERATION
                              : ASI_DISP_SWAP_RETIREMENT_QUIESCE;
    }
}

enum asi_disp_swap_phase asi_disp_swap_phase_state(
    const struct asi_disp_swap_tracker *tracker, uint64_t now_ns,
    uint64_t *next_flip_ns)
{
    uint64_t period;
    uint64_t elapsed;
    uint64_t phases;
    uint64_t next;

    if (tracker == NULL || tracker->phase_valid == 0)
        return ASI_DISP_SWAP_PHASE_UNLOCKED;

    period = tracker->frame_period_ns;
    if (now_ns <= tracker->phase_anchor_ns) {
        next = tracker->phase_anchor_ns + period;
    } else {
        elapsed = now_ns - tracker->phase_anchor_ns;
        phases = elapsed / period + 1u;
        next = tracker->phase_anchor_ns + phases * period;
    }
    if (next_flip_ns != NULL)
        *next_flip_ns = next;

    if (now_ns > tracker->last_completion_ns &&
        now_ns - tracker->last_completion_ns >
            period * ASI_DISP_SWAP_STALE_FRAMES) {
        return ASI_DISP_SWAP_PHASE_STALE;
    }
    return ASI_DISP_SWAP_PHASE_LOCKED;
}

bool asi_disp_swap_should_report(struct asi_disp_swap_tracker *tracker,
                                 uint64_t now_ns)
{
    uint64_t minimum;

    if (tracker == NULL || tracker->frame_period_ns == 0)
        return false;
    minimum = tracker->frame_period_ns * ASI_DISP_SWAP_COALESCE_NUMERATOR /
              ASI_DISP_SWAP_COALESCE_DENOMINATOR;
    if (tracker->have_report != 0 && now_ns >= tracker->last_report_ns &&
        now_ns - tracker->last_report_ns < minimum) {
        tracker->coalesced_count++;
        return false;
    }
    tracker->last_report_ns = now_ns;
    tracker->have_report = 1;
    return true;
}

enum asi_disp_swap_submit_advice asi_disp_swap_submit_advice(
    struct asi_disp_swap_tracker *tracker, uint64_t now_ns)
{
    uint64_t next = 0;
    uint64_t guard;
    enum asi_disp_swap_phase phase;

    if (tracker == NULL)
        return ASI_DISP_SWAP_SUBMIT_NOW;
    phase = asi_disp_swap_phase_state(tracker, now_ns, &next);
    /* With no trustworthy phase there is no penalty window to avoid, and
     * deferring on a guess would only add latency. */
    if (phase != ASI_DISP_SWAP_PHASE_LOCKED)
        return ASI_DISP_SWAP_SUBMIT_NOW;
    guard = tracker->frame_period_ns / ASI_DISP_SWAP_SUBMIT_GUARD_DIVISOR;
    if (next > now_ns && next - now_ns <= guard) {
        tracker->deferred_submit_count++;
        return ASI_DISP_SWAP_SUBMIT_DEFER;
    }
    return ASI_DISP_SWAP_SUBMIT_NOW;
}
