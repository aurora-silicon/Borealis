/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AuroraLidPolicyCore.h"

#include <string.h>

void aurora_lid_config_default(struct aurora_lid_config *out)
{
    if (out == NULL)
        return;

    memset(out, 0, sizeof(*out));
    out->mode = AURORA_LID_POLICY_ANGLE_AND_SWITCH;

    /*
     * DISARMED BY DEFAULT.  Nothing in drivers/AuroraPlatformPower has ever
     * run, no driver in this tree implements a resume path, and this repo's
     * own audit found no wake source Windows can describe.  A default of
     * "true" would mean the very first boot of this driver on real hardware
     * puts the machine into a state nothing has proven it comes back from.
     *
     * The policy still evaluates, still counts and still records its
     * decisions with this false; only the emission is withheld.  See
     * README.md, "How to arm it".
     */
    out->sleep_request_enabled = false;

    out->close_centidegrees = AURORA_LID_CLOSE_CENTIDEG_DEFAULT;
    out->open_centidegrees = AURORA_LID_OPEN_CENTIDEG_DEFAULT;
    out->close_debounce_ms = AURORA_LID_CLOSE_DEBOUNCE_MS_DEFAULT;
    out->open_debounce_ms = AURORA_LID_OPEN_DEBOUNCE_MS_DEFAULT;

    out->plausible_raw_min = AURORA_LID_PLAUSIBLE_RAW_MIN_DEFAULT;
    out->plausible_raw_max = AURORA_LID_PLAUSIBLE_RAW_MAX_DEFAULT;
    out->arm_raw = AURORA_LID_ARM_RAW_DEFAULT;
    out->require_arm = true;

    out->sample_stale_ms = AURORA_LID_SAMPLE_STALE_MS_DEFAULT;
    out->rearm_ms = AURORA_LID_REARM_MS_DEFAULT;
}

int aurora_lid_config_validate(const struct aurora_lid_config *config)
{
    if (config == NULL)
        return AURORA_LID_ERR_ARGUMENT;

    if ((int)config->mode < 0 || (int)config->mode > (int)AURORA_LID_POLICY_MAX)
        return AURORA_LID_ERR_RANGE;

    if (config->close_centidegrees < 0 || config->close_centidegrees > AURORA_LID_CENTIDEG_MAX)
        return AURORA_LID_ERR_RANGE;
    if (config->open_centidegrees < 0 || config->open_centidegrees > AURORA_LID_CENTIDEG_MAX)
        return AURORA_LID_ERR_RANGE;

    /*
     * Strictly less than, not less-or-equal.  A zero-width hysteresis band on
     * a 1-LSB sensor is an oscillator: one count of jitter at the boundary
     * would toggle the arbitrated state on alternate ticks, and every OPEN ->
     * CLOSED edge is a sleep request.
     */
    if (config->close_centidegrees >= config->open_centidegrees)
        return AURORA_LID_ERR_RANGE;

    if (config->close_debounce_ms > AURORA_LID_DEBOUNCE_MS_MAX)
        return AURORA_LID_ERR_RANGE;
    if (config->open_debounce_ms > AURORA_LID_DEBOUNCE_MS_MAX)
        return AURORA_LID_ERR_RANGE;

    if (config->plausible_raw_min >= config->plausible_raw_max)
        return AURORA_LID_ERR_RANGE;

    /*
     * An arm threshold outside the plausibility band can never be reached,
     * because arming only considers samples that already passed the band.
     * That would leave the angle source permanently unable to report CLOSED
     * while looking, from the outside, like it was simply never used.
     */
    if (config->require_arm) {
        if (config->arm_raw < config->plausible_raw_min ||
            config->arm_raw > config->plausible_raw_max)
            return AURORA_LID_ERR_RANGE;
    }

    return AURORA_LID_OK;
}

void aurora_lid_policy_init(struct aurora_lid_policy *policy)
{
    if (policy == NULL)
        return;

    memset(policy, 0, sizeof(*policy));
    aurora_lid_config_default(&policy->config);

    policy->state = AURORA_LID_STATE_UNKNOWN;
    policy->candidate = AURORA_LID_STATE_UNKNOWN;
    policy->angle_state = AURORA_LID_STATE_UNKNOWN;
    policy->last_veto = AURORA_LID_VETO_NONE;
    policy->observed_min_centidegrees = AURORA_LID_CENTIDEG_MAX;
    policy->observed_max_centidegrees = 0;
}

int aurora_lid_policy_configure(struct aurora_lid_policy *policy,
                                const struct aurora_lid_config *config)
{
    int status;

    if (policy == NULL || config == NULL)
        return AURORA_LID_ERR_ARGUMENT;

    status = aurora_lid_config_validate(config);
    if (status != AURORA_LID_OK)
        return status;

    policy->config = *config;
    return AURORA_LID_OK;
}

const char *aurora_lid_veto_name(enum aurora_lid_veto veto)
{
    switch (veto) {
    case AURORA_LID_VETO_NONE:              return "none";
    case AURORA_LID_VETO_POLICY_DISABLED:   return "policy-disabled";
    case AURORA_LID_VETO_OBSERVE_ONLY:      return "observe-only";
    case AURORA_LID_VETO_ACTION_DISABLED:   return "action-disabled";
    case AURORA_LID_VETO_NO_SOURCE:         return "no-source";
    case AURORA_LID_VETO_ANGLE_STALE:       return "angle-stale";
    case AURORA_LID_VETO_ANGLE_IMPLAUSIBLE: return "angle-implausible";
    case AURORA_LID_VETO_ANGLE_NOT_ARMED:   return "angle-not-armed";
    case AURORA_LID_VETO_SOURCES_DISAGREE:  return "sources-disagree";
    case AURORA_LID_VETO_DEBOUNCE:          return "debounce";
    case AURORA_LID_VETO_NO_EDGE:           return "no-edge";
    case AURORA_LID_VETO_REARM_PENDING:     return "rearm-pending";
    default:                                return "unknown";
    }
}

static bool aurora_lid_mode_uses_angle(enum aurora_lid_policy_mode mode)
{
    return mode == AURORA_LID_POLICY_ANGLE_AND_SWITCH ||
           mode == AURORA_LID_POLICY_ANGLE_ONLY ||
           mode == AURORA_LID_POLICY_OBSERVE_ONLY;
}

static bool aurora_lid_mode_uses_switch(enum aurora_lid_policy_mode mode)
{
    return mode == AURORA_LID_POLICY_ANGLE_AND_SWITCH ||
           mode == AURORA_LID_POLICY_SWITCH_ONLY ||
           mode == AURORA_LID_POLICY_OBSERVE_ONLY;
}

static bool aurora_lid_mode_acts(enum aurora_lid_policy_mode mode)
{
    return mode == AURORA_LID_POLICY_ANGLE_AND_SWITCH ||
           mode == AURORA_LID_POLICY_SWITCH_ONLY ||
           mode == AURORA_LID_POLICY_ANGLE_ONLY;
}

static void aurora_lid_note_angle(struct aurora_lid_policy *policy, int32_t centidegrees)
{
    if (!policy->observed_any) {
        policy->observed_min_centidegrees = centidegrees;
        policy->observed_max_centidegrees = centidegrees;
        policy->observed_any = true;
        return;
    }
    if (centidegrees < policy->observed_min_centidegrees)
        policy->observed_min_centidegrees = centidegrees;
    if (centidegrees > policy->observed_max_centidegrees)
        policy->observed_max_centidegrees = centidegrees;
}

/*
 * Track the angle sample counter and decide whether the source is stale.
 * `now_ms` is the caller's clock; the first observation of the counter starts
 * the staleness window rather than immediately declaring it fresh, so a device
 * that answers with a frozen counter from the very first tick is caught.
 */
static bool aurora_lid_angle_is_stale(struct aurora_lid_policy *policy,
                                      const struct aurora_lid_input *input)
{
    if (!policy->angle_counter_seen) {
        policy->angle_counter_seen = true;
        policy->angle_counter = input->angle_sample_counter;
        policy->angle_counter_moved_ms = input->now_ms;
        return false;
    }

    if (input->angle_sample_counter != policy->angle_counter) {
        policy->angle_counter = input->angle_sample_counter;
        policy->angle_counter_moved_ms = input->now_ms;
        return false;
    }

    if (input->now_ms < policy->angle_counter_moved_ms) {
        /* A clock that went backwards is not evidence of freshness.  Re-base
         * and treat this tick as fresh rather than inventing a huge delta. */
        policy->angle_counter_moved_ms = input->now_ms;
        return false;
    }

    return (input->now_ms - policy->angle_counter_moved_ms) >=
           (uint64_t)policy->config.sample_stale_ms;
}

/*
 * Evaluate the hinge angle.  Returns the angle source's opinion, or UNKNOWN if
 * it has none this tick, and sets *veto to the reason when it declines.
 */
static enum aurora_lid_state aurora_lid_eval_angle(struct aurora_lid_policy *policy,
                                                   const struct aurora_lid_input *input,
                                                   enum aurora_lid_veto *veto)
{
    const struct aurora_lid_config *config = &policy->config;

    *veto = AURORA_LID_VETO_NONE;

    if (!input->angle_present || !input->angle_have_sample) {
        policy->angle_state = AURORA_LID_STATE_UNKNOWN;
        return AURORA_LID_STATE_UNKNOWN;
    }

    if (aurora_lid_angle_is_stale(policy, input)) {
        policy->angle_stale_ticks++;
        *veto = AURORA_LID_VETO_ANGLE_STALE;
        /*
         * A stale source forgets its opinion.  Holding the last angle_state
         * would let a minute-old "3 degrees" close the lid the moment the
         * switch happened to agree.
         */
        policy->angle_state = AURORA_LID_STATE_UNKNOWN;
        return AURORA_LID_STATE_UNKNOWN;
    }

    if (input->angle_raw < config->plausible_raw_min ||
        input->angle_raw > config->plausible_raw_max) {
        policy->angle_implausible++;
        *veto = AURORA_LID_VETO_ANGLE_IMPLAUSIBLE;
        /* Discard the sample; keep the previous opinion rather than inventing
         * a new one from a byte we do not believe. */
        return policy->angle_state;
    }

    policy->angle_samples_seen++;
    aurora_lid_note_angle(policy, input->angle_centidegrees);

    if (input->angle_raw >= config->arm_raw)
        policy->angle_armed = true;

    if (input->angle_centidegrees >= config->open_centidegrees) {
        policy->angle_state = AURORA_LID_STATE_OPEN;
    } else if (input->angle_centidegrees <= config->close_centidegrees) {
        if (config->require_arm && !policy->angle_armed) {
            *veto = AURORA_LID_VETO_ANGLE_NOT_ARMED;
            /*
             * Not "OPEN" and not "CLOSED": the source has no usable opinion
             * until it has seen the hinge move.  Reporting OPEN here would be
             * a lie that could out-vote a correct switch reading.
             */
            policy->angle_state = AURORA_LID_STATE_UNKNOWN;
        } else {
            policy->angle_state = AURORA_LID_STATE_CLOSED;
        }
    }
    /* Between the thresholds the previous angle_state is held.  That is the
     * hysteresis. */

    return policy->angle_state;
}

int aurora_lid_policy_tick(struct aurora_lid_policy *policy,
                           const struct aurora_lid_input *input,
                           struct aurora_lid_decision *out)
{
    enum aurora_lid_state angle = AURORA_LID_STATE_UNKNOWN;
    enum aurora_lid_state sw = AURORA_LID_STATE_UNKNOWN;
    enum aurora_lid_state candidate = AURORA_LID_STATE_UNKNOWN;
    enum aurora_lid_veto angle_veto = AURORA_LID_VETO_NONE;
    enum aurora_lid_veto veto = AURORA_LID_VETO_NONE;
    enum aurora_lid_source deciding = AURORA_LID_SOURCE_NONE;
    bool use_angle;
    bool use_switch;
    uint32_t debounce_ms;

    if (policy == NULL || input == NULL || out == NULL)
        return AURORA_LID_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    policy->ticks++;

    if (policy->config.mode == AURORA_LID_POLICY_DISABLED) {
        policy->state = AURORA_LID_STATE_UNKNOWN;
        policy->candidate = AURORA_LID_STATE_UNKNOWN;
        policy->have_settled = false;
        policy->last_veto = AURORA_LID_VETO_POLICY_DISABLED;
        out->state = AURORA_LID_STATE_UNKNOWN;
        out->deciding = AURORA_LID_SOURCE_NONE;
        out->request_sleep = false;
        out->veto = AURORA_LID_VETO_POLICY_DISABLED;
        return AURORA_LID_OK;
    }

    use_angle = aurora_lid_mode_uses_angle(policy->config.mode);
    use_switch = aurora_lid_mode_uses_switch(policy->config.mode);

    if (use_angle)
        angle = aurora_lid_eval_angle(policy, input, &angle_veto);

    if (use_switch && input->switch_present) {
        policy->switch_reads++;
        sw = input->switch_lid_open ? AURORA_LID_STATE_OPEN : AURORA_LID_STATE_CLOSED;
    }

    /* -- arbitrate -------------------------------------------------------- */

    if (angle != AURORA_LID_STATE_UNKNOWN && sw != AURORA_LID_STATE_UNKNOWN) {
        if (angle == sw) {
            candidate = angle;
            deciding = AURORA_LID_SOURCE_BOTH;
        } else {
            /*
             * Two sensors on two transports disagree about a binary fact.  One
             * of them is wrong and we cannot tell which.  Resolve to OPEN --
             * the state that cannot cost the user their session -- and count
             * it, because a persistent disagreement is the single most
             * interesting thing this driver can report from a hardware run.
             */
            policy->disagreements++;
            candidate = AURORA_LID_STATE_OPEN;
            deciding = AURORA_LID_SOURCE_BOTH;
            veto = AURORA_LID_VETO_SOURCES_DISAGREE;
        }
    } else if (angle != AURORA_LID_STATE_UNKNOWN) {
        candidate = angle;
        deciding = AURORA_LID_SOURCE_ANGLE;
        if (angle_veto != AURORA_LID_VETO_NONE)
            veto = angle_veto;
    } else if (sw != AURORA_LID_STATE_UNKNOWN) {
        candidate = sw;
        deciding = AURORA_LID_SOURCE_SWITCH;
    } else {
        candidate = AURORA_LID_STATE_UNKNOWN;
        deciding = AURORA_LID_SOURCE_NONE;
        veto = (angle_veto != AURORA_LID_VETO_NONE) ? angle_veto : AURORA_LID_VETO_NO_SOURCE;
    }

    /* -- debounce --------------------------------------------------------- */

    if (candidate != policy->candidate) {
        policy->candidate = candidate;
        policy->candidate_since_ms = input->now_ms;
    }

    debounce_ms = (candidate == AURORA_LID_STATE_CLOSED) ? policy->config.close_debounce_ms
                                                         : policy->config.open_debounce_ms;

    if (candidate != policy->state) {
        uint64_t held;

        if (input->now_ms < policy->candidate_since_ms) {
            /* Clock went backwards; re-base rather than accept an instant
             * transition or an unbounded wait. */
            policy->candidate_since_ms = input->now_ms;
            held = 0;
        } else {
            held = input->now_ms - policy->candidate_since_ms;
        }

        if (held < (uint64_t)debounce_ms) {
            if (veto == AURORA_LID_VETO_NONE)
                veto = AURORA_LID_VETO_DEBOUNCE;
            out->state = policy->state;
            out->deciding = deciding;
            out->request_sleep = false;
            out->veto = veto;
            /*
             * Only a suppressed CLOSE is a veto worth counting or remembering.
             * Counting every steady-state tick would bury the one interesting
             * reason under thousands of "nothing happened", and `last_veto` is
             * the field a hardware session reads to answer "the lid shut and
             * nothing happened -- why".
             */
            if (candidate == AURORA_LID_STATE_CLOSED) {
                policy->last_veto = veto;
                policy->sleep_vetoes++;
            }
            return AURORA_LID_OK;
        }

        /* The transition happens. */
        if (candidate == AURORA_LID_STATE_CLOSED) {
            policy->closes++;
        } else if (candidate == AURORA_LID_STATE_OPEN) {
            policy->opens++;
            /* Seeing the lid open is what re-arms the request. */
            policy->sleep_requested = false;
        }

        {
            enum aurora_lid_state previous = policy->state;
            bool settled = policy->have_settled;

            policy->state = candidate;
            policy->have_settled = true;

            /* -- act ------------------------------------------------------ */

            out->state = policy->state;
            out->deciding = deciding;

            if (candidate != AURORA_LID_STATE_CLOSED) {
                veto = (veto != AURORA_LID_VETO_NONE) ? veto : AURORA_LID_VETO_NO_EDGE;
            } else if (!settled || previous != AURORA_LID_STATE_OPEN) {
                /*
                 * The first settled state, or a CLOSED arrived at from
                 * UNKNOWN.  This is a machine that booted, resumed or hot-
                 * plugged its sensor with the lid already shut.  It is not an
                 * edge this driver watched happen, and it must not sleep the
                 * machine -- otherwise a clamshell boot is an infinite sleep
                 * loop and a resume is a re-sleep.
                 */
                veto = AURORA_LID_VETO_NO_EDGE;
            } else if (veto != AURORA_LID_VETO_NONE) {
                /* Keep the more specific reason already recorded. */
            } else if (policy->config.mode == AURORA_LID_POLICY_OBSERVE_ONLY) {
                veto = AURORA_LID_VETO_OBSERVE_ONLY;
            } else if (!aurora_lid_mode_acts(policy->config.mode)) {
                veto = AURORA_LID_VETO_OBSERVE_ONLY;
            } else if (!policy->config.sleep_request_enabled) {
                veto = AURORA_LID_VETO_ACTION_DISABLED;
            } else if (policy->sleep_requested) {
                veto = AURORA_LID_VETO_REARM_PENDING;
            } else if (policy->have_requested &&
                       input->now_ms >= policy->last_request_ms &&
                       (input->now_ms - policy->last_request_ms) <
                           (uint64_t)policy->config.rearm_ms) {
                veto = AURORA_LID_VETO_REARM_PENDING;
            } else {
                out->request_sleep = true;
                out->veto = AURORA_LID_VETO_NONE;
                policy->sleep_requested = true;
                policy->have_requested = true;
                policy->last_request_ms = input->now_ms;
                policy->sleep_requests++;
                policy->last_veto = AURORA_LID_VETO_NONE;
                return AURORA_LID_OK;
            }

            out->request_sleep = false;
            out->veto = veto;
            if (candidate == AURORA_LID_STATE_CLOSED) {
                policy->last_veto = veto;
                policy->sleep_vetoes++;
            }
            return AURORA_LID_OK;
        }
    }

    /* No transition: the published state already equals the candidate. */
    if (veto == AURORA_LID_VETO_NONE)
        veto = AURORA_LID_VETO_NO_EDGE;

    out->state = policy->state;
    out->deciding = deciding;
    out->request_sleep = false;
    out->veto = veto;
    /* A steady state is not a veto.  A persistent disagreement is, and it is
     * the one steady-state condition worth remembering. */
    if (veto == AURORA_LID_VETO_SOURCES_DISAGREE)
        policy->last_veto = veto;
    return AURORA_LID_OK;
}
