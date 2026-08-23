/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef AURORA_LID_POLICY_CORE_H
#define AURORA_LID_POLICY_CORE_H

/*
 * Aurora platform power -- the lid policy state machine.
 *
 * Portable, host-tested, no MMIO, no WDK, no allocation, no clock of its own.
 * Everything here is a pure function of the inputs the caller hands it, which
 * is the point: the decision to put a machine to sleep is the single most
 * destructive thing this repository can do to an untested driver stack, and it
 * must be reproducible on a laptop with `cc`.
 *
 * ==========================================================================
 * WHAT THIS DECIDES, AND WHAT IT DOES NOT
 * ==========================================================================
 * It decides one thing: "is the lid shut, and if so should we ask Windows to
 * sleep right now?"  It does not decide what sleep means -- that is Windows'
 * job, and on this platform the answer is Modern Standby (see README.md, "Why
 * S0 low-power idle and not S3").  It does not touch hardware and it does not
 * know what a HID report is.
 *
 * ==========================================================================
 * TWO SOURCES, NEITHER OF WHICH IS TRUSTED ALONE
 * ==========================================================================
 * 1. THE HINGE ANGLE, from the AOP EPIC service "las"
 *    (drivers/AppleLidAngle).  A single unsigned byte.  Asahi registers the
 *    channel as IIO_ANGL with IIO_CHAN_INFO_RAW and publishes NO scale
 *    attribute (linux-asahi 030248d39b40, drivers/iio/common/aop_sensors/
 *    aop_las.rs:50-56), so upstream does not establish that the byte is
 *    degrees -- only that it tracks the hinge.  AppleLidAngle ships the
 *    "degrees" hypothesis as a registry-overridable affine map.
 *
 *    THAT UNCERTAINTY LANDS HERE.  A threshold in centidegrees computed from
 *    a possibly-wrong scale is a threshold that might fire with the lid wide
 *    open.  Three independent guards below make a wrong scale fail closed --
 *    no sleep -- rather than fail asleep:
 *      - the plausibility band, on the RAW byte, before any scale is applied;
 *      - the arming rule: the angle source may never report CLOSED until it
 *        has first seen the lid demonstrably OPEN in this boot;
 *      - the switch veto (below).
 *
 * 2. THE LID SWITCH, from the SMC key MSLD.  A real binary lid sensor, read
 *    over a completely different transport (drivers/AppleSmc, RTKit endpoint
 *    0x20).  Asahi's drivers/input/misc/macsmc-input.c:117 probes SMC_KEY(MSLD)
 *    and :145-149 reads it for the initial SW_LID state; event type 0x7203
 *    (:34) is the change notification.  This is what Windows would call a lid
 *    switch, and it is the closest thing this machine has to PNP0C0D.
 *
 * When both are available and they DISAGREE, the arbitrated state is OPEN.
 * Not "trust the switch", not "trust the angle" -- OPEN.  Disagreement means
 * one of two sensors is wrong and we do not know which, and the failure modes
 * are not symmetric: a missed sleep costs battery, a spurious sleep on a
 * machine whose resume path has never run costs the session.
 *
 * ==========================================================================
 * THE DEFAULT THRESHOLD, AND WHY IT IS WHERE IT IS
 * ==========================================================================
 *   close at   5.00 degrees  (AURORA_LID_CLOSE_CENTIDEG_DEFAULT = 500)
 *   re-open at 15.00 degrees (AURORA_LID_OPEN_CENTIDEG_DEFAULT  = 1500)
 *
 * A 10-degree hysteresis band on a sensor whose finest resolution is 1 LSB --
 * one degree under the shipped scale -- is ten counts of dead zone.  No
 * plausible noise floor on a hinge sensor crosses that, and no human motion
 * ends inside it: a lid is either being shut or being opened.
 *
 * 5 degrees rather than 0 because a MacBook lid rests against its stop with
 * the sensor reading a small nonzero value, and because a threshold of 0 can
 * only be reached by a sensor that is right; a threshold of 5 is reached by a
 * sensor that is right and rejected by one that is stuck at 0 (the stuck-at-0
 * case is caught by the arming rule, which requires having seen it open).
 *
 * EVERY ONE OF THESE IS A REGISTRY DWORD.  If the hardware session shows the
 * byte is a fraction of full scale rather than degrees, the fix is
 * AppleLidAngle's ScaleNumerator/ScaleDenominator -- and if that is not
 * enough, the fix here is CloseAngleCentidegrees.  Neither is a rebuild.
 *
 * ==========================================================================
 * THE OPT-OUT
 * ==========================================================================
 * Four independent switches, any one of which disables lid-driven sleep:
 *   1. LidPolicy = 0 (Disabled) -- the state machine stops evaluating.
 *   2. LidPolicy = 4 (ObserveOnly) -- it evaluates and counts, never acts.
 *   3. SleepRequestEnabled = 0 -- a separate gate on the action, so the policy
 *      can be observed working before it is allowed to do anything.
 *   4. The Windows sleep-button power action, which is what actually consumes
 *      the HID System Sleep usage this driver emits.  Setting it to "Do
 *      nothing" disables the feature from the Settings UI with no registry
 *      editing at all.  This is a consequence of the mechanism chosen in
 *      README.md and is the reason that mechanism was chosen.
 *
 * Gates 1-3 live here.  Gate 4 lives in Windows and this core never sees it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- status --------------------------------------------------------------- */

enum aurora_lid_status {
    AURORA_LID_OK = 0,
    AURORA_LID_ERR_ARGUMENT = -1,
    AURORA_LID_ERR_RANGE = -2,
};

/* -- configuration -------------------------------------------------------- */

enum aurora_lid_policy_mode {
    /* Evaluate nothing.  The state machine reports UNKNOWN forever. */
    AURORA_LID_POLICY_DISABLED = 0,
    /* Both sources, arbitrated.  The shipped default. */
    AURORA_LID_POLICY_ANGLE_AND_SWITCH = 1,
    /* SMC MSLD only.  The mode to use if the AOP is not published, or if the
     * hardware session shows the angle byte is not what we think. */
    AURORA_LID_POLICY_SWITCH_ONLY = 2,
    /* Hinge angle only.  Loses the switch veto; for bring-up, not for use. */
    AURORA_LID_POLICY_ANGLE_ONLY = 3,
    /* Evaluate everything, count everything, act on nothing. */
    AURORA_LID_POLICY_OBSERVE_ONLY = 4,

    AURORA_LID_POLICY_MAX = AURORA_LID_POLICY_OBSERVE_ONLY,
};

#define AURORA_LID_CENTIDEG_MAX 36000

#define AURORA_LID_CLOSE_CENTIDEG_DEFAULT   500   /*  5.00 degrees */
#define AURORA_LID_OPEN_CENTIDEG_DEFAULT    1500  /* 15.00 degrees */
#define AURORA_LID_CLOSE_DEBOUNCE_MS_DEFAULT 750u
#define AURORA_LID_OPEN_DEBOUNCE_MS_DEFAULT  250u
#define AURORA_LID_DEBOUNCE_MS_MAX           60000u

/*
 * The plausibility band, applied to the RAW byte before any scale.  Anything
 * outside it is discarded as a sample -- not clamped, not converted, not fed
 * to the state machine.  180 rather than 255 because a laptop hinge that opens
 * to roughly 130 degrees cannot legitimately report 200 under any scale that
 * makes the byte degrees, and because a raw value in the top of the range is
 * exactly what a stuck bus or a misparsed payload looks like.
 *
 * If the hardware session shows the byte is a fraction of full scale, the
 * observed maximum will be near 255 and PlausibleRawMax must be raised.  The
 * driver's telemetry records the observed range for precisely that reason.
 */
#define AURORA_LID_PLAUSIBLE_RAW_MIN_DEFAULT 0u
#define AURORA_LID_PLAUSIBLE_RAW_MAX_DEFAULT 180u

/*
 * The arming threshold, also on the RAW byte.  Until a plausible sample at or
 * above this has been seen in this boot, the angle source may report OPEN but
 * may NEVER report CLOSED.
 *
 * This is the single most important guard in the file.  A sensor stuck at 0, a
 * misdecoded payload that is always 0, a scale that maps everything to 0 -- all
 * of them produce "the lid is shut" forever, and all of them are indis-
 * tinguishable from a genuinely shut lid on the evidence of one sample.  They
 * are perfectly distinguishable on the evidence of a boot: a real lid that is
 * being used gets opened.
 *
 * 40 (raw) is well above any resting-closed reading and well below the ~130
 * the hinge actually reaches.
 */
#define AURORA_LID_ARM_RAW_DEFAULT 40u

/*
 * How long the angle sample counter may stand still before the angle source is
 * declared dead.  AppleLidAngle drains its rings on a 50 ms timer and the AOP
 * pushes reports unsolicited, so a counter that has not moved in five seconds
 * means the coprocessor stopped talking.
 *
 * A dead angle source may not sleep the machine.  It must not: the last thing
 * it said may have been "3 degrees" a minute ago, and acting on that is how a
 * machine goes to sleep while its owner is typing.
 */
#define AURORA_LID_SAMPLE_STALE_MS_DEFAULT 5000u

/*
 * After a sleep request, the lid must be seen OPEN again before another can be
 * emitted -- and at minimum this long must pass.  The floor exists because a
 * Modern Standby entry is not instantaneous and the policy keeps running
 * through it; without it a lid that stays shut would emit a request on every
 * tick.
 */
#define AURORA_LID_REARM_MS_DEFAULT 10000u

struct aurora_lid_config {
    enum aurora_lid_policy_mode mode;

    /* The action gate.  Separate from `mode` on purpose: it lets an operator
     * watch the policy make correct decisions for a whole session before
     * allowing any of them to reach Windows. */
    bool sleep_request_enabled;

    int32_t  close_centidegrees;
    int32_t  open_centidegrees;
    uint32_t close_debounce_ms;
    uint32_t open_debounce_ms;

    uint8_t  plausible_raw_min;
    uint8_t  plausible_raw_max;
    uint8_t  arm_raw;
    bool     require_arm;

    uint32_t sample_stale_ms;
    uint32_t rearm_ms;
};

void aurora_lid_config_default(struct aurora_lid_config *out);

/*
 * Fail-closed validation.  Rejects:
 *   - an unknown mode;
 *   - close >= open (no hysteresis band, or an inverted one);
 *   - either threshold outside [0, 36000];
 *   - a debounce over AURORA_LID_DEBOUNCE_MS_MAX;
 *   - plausible_raw_min >= plausible_raw_max;
 *   - an arm threshold outside the plausibility band, which would make the
 *     angle source unarmable and silently useless.
 */
int aurora_lid_config_validate(const struct aurora_lid_config *config);

/* -- inputs --------------------------------------------------------------- */

enum aurora_lid_state {
    AURORA_LID_STATE_UNKNOWN = 0,
    AURORA_LID_STATE_OPEN = 1,
    AURORA_LID_STATE_CLOSED = 2,
};

enum aurora_lid_source {
    AURORA_LID_SOURCE_NONE = 0,
    AURORA_LID_SOURCE_ANGLE = 1,
    AURORA_LID_SOURCE_SWITCH = 2,
    AURORA_LID_SOURCE_BOTH = 3,
};

/*
 * One observation.  The caller supplies its own monotonic millisecond clock;
 * this core never reads one, which is what makes the whole state machine
 * testable by handing it a sequence of times.
 */
struct aurora_lid_input {
    uint64_t now_ms;

    /* The hinge angle, straight out of IOCTL_APPLE_LID_ANGLE_GET_STATE. */
    bool     angle_present;        /* the device answered at all */
    bool     angle_have_sample;    /* it has ever received a sample */
    uint8_t  angle_raw;
    int32_t  angle_centidegrees;
    uint64_t angle_sample_counter; /* SamplesReceived; monotonic */

    /* The SMC lid switch, from key MSLD. */
    bool switch_present;
    bool switch_lid_open;
};

/* -- decisions ------------------------------------------------------------ */

/*
 * Why a close did not become a sleep request.  This is the field a hardware
 * session reads first: "the lid shut and nothing happened" has eleven distinct
 * causes and they need eleven distinct answers.
 */
enum aurora_lid_veto {
    AURORA_LID_VETO_NONE = 0,
    AURORA_LID_VETO_POLICY_DISABLED = 1,
    AURORA_LID_VETO_OBSERVE_ONLY = 2,
    AURORA_LID_VETO_ACTION_DISABLED = 3,   /* SleepRequestEnabled == 0 */
    AURORA_LID_VETO_NO_SOURCE = 4,
    AURORA_LID_VETO_ANGLE_STALE = 5,
    AURORA_LID_VETO_ANGLE_IMPLAUSIBLE = 6,
    AURORA_LID_VETO_ANGLE_NOT_ARMED = 7,
    AURORA_LID_VETO_SOURCES_DISAGREE = 8,
    AURORA_LID_VETO_DEBOUNCE = 9,
    AURORA_LID_VETO_NO_EDGE = 10,          /* already closed, or first settle */
    AURORA_LID_VETO_REARM_PENDING = 11,
};

struct aurora_lid_decision {
    enum aurora_lid_state  state;     /* the arbitrated, debounced lid state */
    enum aurora_lid_source deciding;  /* what produced it */
    bool                   request_sleep;
    enum aurora_lid_veto   veto;      /* NONE iff request_sleep is true */
};

/* -- the state machine ---------------------------------------------------- */

struct aurora_lid_policy {
    struct aurora_lid_config config;

    /* Arbitration */
    enum aurora_lid_state state;          /* the published, debounced state */
    enum aurora_lid_state candidate;      /* what the sources say right now */
    uint64_t              candidate_since_ms;
    bool                  have_settled;   /* a state was published at least once */

    /* Angle source */
    enum aurora_lid_state angle_state;    /* held across the hysteresis band */
    bool                  angle_armed;
    uint64_t              angle_counter;
    uint64_t              angle_counter_moved_ms;
    bool                  angle_counter_seen;

    /* Action */
    bool     sleep_requested;    /* cleared when the lid is seen OPEN again */
    uint64_t last_request_ms;
    bool     have_requested;

    /* Observations.  Never used to make a decision. */
    uint64_t ticks;
    uint64_t angle_samples_seen;
    uint64_t angle_implausible;
    uint64_t angle_stale_ticks;
    uint64_t switch_reads;
    uint64_t disagreements;
    uint64_t closes;
    uint64_t opens;
    uint64_t sleep_requests;
    uint64_t sleep_vetoes;
    enum aurora_lid_veto last_veto;
    int32_t  observed_min_centidegrees;
    int32_t  observed_max_centidegrees;
    bool     observed_any;
};

/*
 * Initialise with the shipped defaults.  The initial state is UNKNOWN and
 * `have_settled` is false, which together guarantee the property that matters
 * most at start: a machine booted with the lid already shut does not sleep
 * itself.  A request requires an OPEN -> CLOSED edge this driver watched
 * happen, not a CLOSED it merely woke up to.
 */
void aurora_lid_policy_init(struct aurora_lid_policy *policy);

/* Replace the configuration.  Validates first and leaves the policy untouched
 * on failure -- a bad registry value must not disarm the guards. */
int aurora_lid_policy_configure(struct aurora_lid_policy *policy,
                                const struct aurora_lid_config *config);

/*
 * Feed one observation.  Pure: same policy state + same input => same output.
 *
 * Ordering, and every step is load-bearing:
 *   1. mode == DISABLED             -> UNKNOWN, veto POLICY_DISABLED, stop.
 *   2. angle: staleness, then plausibility, then arming, then hysteresis.
 *   3. switch: straight through (it is already binary).
 *   4. arbitrate; disagreement forces OPEN and counts.
 *   5. debounce the candidate into the published state.
 *   6. request only on a watched OPEN -> CLOSED edge, subject to the action
 *      gate, the observe-only gate and the re-arm floor.
 *
 * Returns AURORA_LID_ERR_ARGUMENT for a NULL argument, AURORA_LID_OK
 * otherwise.  There is no failure mode that produces a request.
 */
int aurora_lid_policy_tick(struct aurora_lid_policy *policy,
                           const struct aurora_lid_input *input,
                           struct aurora_lid_decision *out);

/* Human-readable veto name, for telemetry decoders and logs.  Never NULL. */
const char *aurora_lid_veto_name(enum aurora_lid_veto veto);

#endif /* AURORA_LID_POLICY_CORE_H */
