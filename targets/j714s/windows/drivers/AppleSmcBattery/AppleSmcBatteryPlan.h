/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_BATTERY_PLAN_H
#define NTASI_APPLE_SMC_BATTERY_PLAN_H

/*
 * The poll plan: which SMC keys the miniport reads, at what width, how often,
 * and when a new reading is worth waking Windows for.
 *
 * AppleSmcBatteryCore.c decides what a payload *means*.  This module decides
 * what the driver *does*, and it is separated for the same reason: the parts
 * that can be wrong without crashing are the parts that need host tests.
 * Nothing here has a WDK, MMIO or RTKit dependency.
 *
 * WIDTHS ARE NOT INVENTED HERE.  Every entry carries the width the decoder in
 * AppleSmcBatteryCore.c will accept, and a host test asserts the two agree for
 * every key in both directions.  At run time the driver still asks the SMC
 * (GET_KEY_INFO) for the real width once per session and refuses any key whose
 * firmware width disagrees with the catalogue, rather than reading the number
 * of bytes it wished for.  A firmware that changed one of these widths is a
 * firmware whose meaning we no longer know.
 *
 * NOTHING HERE WRITES.  The catalogue is a closed list of read-only telemetry
 * keys; a host test asserts no charge-control 4CC ever appears in it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleSmcBatteryCore.h"

/*
 * A key the miniport reads every poll.
 *
 * `required` marks the keys whose absence makes the report unpublishable
 * (NTASI_SMC_BATTERY_FATAL_MASK in the core: cell count, full-charge capacity,
 * remaining charge).  Everything else degrades to a BATTERY_UNKNOWN_* sentinel
 * or to a coarser charge state.
 */
struct ntasi_smc_battery_key {
    char name[5]; /* NUL-terminated 4CC, e.g. "B0FC" */
    uint32_t key; /* big-endian packing, ntasi_smc_key_encode() order */
    uint8_t size; /* the one width AppleSmcBatteryCore.c will accept */
    bool required;
};

/* Number of entries in the poll catalogue. */
size_t ntasi_smc_battery_plan_count(void);

/* Entry `index`, or NULL when out of range. */
const struct ntasi_smc_battery_key *ntasi_smc_battery_plan_at(size_t index);

/* Look a catalogue entry up by packed key, or NULL. */
const struct ntasi_smc_battery_key *
ntasi_smc_battery_plan_find(uint32_t key);

/*
 * Poll cadence.  There is no notification interrupt on this platform and
 * there must not be one (see AppleSmcBatteryCore.h), so every change Windows
 * ever sees is found by polling.
 *
 * Idle is deliberately slow: each poll is ~22 bounded mailbox round trips
 * against the coprocessor that is also the system PMU, and battery state does
 * not move fast.  It tightens when the numbers are moving (charging) or when
 * being late would matter (low charge), which is the same shape macOS and
 * Linux's power_supply pollers use.
 */
#define NTASI_SMC_BATTERY_POLL_IDLE_MS     30000u
#define NTASI_SMC_BATTERY_POLL_ACTIVE_MS   10000u
#define NTASI_SMC_BATTERY_POLL_LOW_MS       5000u
/* Retry cadence while the report is not publishable or the transport is down.
 * Faster than idle, because this is the state a boot starts in and the battery
 * does not appear until it clears -- but still bounded well away from a spin. */
#define NTASI_SMC_BATTERY_POLL_RETRY_MS     3000u

/* Below this fraction of FullChargedCapacity, poll at the low-charge rate. */
#define NTASI_SMC_BATTERY_LOW_PERCENT 20u

uint32_t ntasi_smc_battery_poll_interval_ms(
    const struct ntasi_smc_battery_report *report, bool publishable);

/*
 * True when `next` differs from `previous` in a way Windows must be told
 * about (BatteryClassStatusNotify).  Rate and voltage jitter on their own are
 * deliberately not a notification: they move on every single poll, and waking
 * the whole composite-battery stack 2880 times a day to report a 3 mW change
 * is how a polled battery driver becomes a power regression.
 *
 * `capacity_delta_mwh` is the granularity below which a capacity change is
 * treated as noise.
 */
#define NTASI_SMC_BATTERY_CAPACITY_GRANULARITY_MWH 100u

bool ntasi_smc_battery_status_changed(
    const struct ntasi_smc_battery_report *previous,
    const struct ntasi_smc_battery_report *next,
    uint32_t capacity_delta_mwh);

/*
 * How long a report may go unrefreshed before it stops being an answer.
 *
 * This is the other half of the fail-closed rule.  The gate in
 * AppleSmcBatteryCore.c refuses a report that is INCOMPLETE; this refuses one
 * that is merely OLD, which is the same defect with a delay: a poll loop that
 * stops -- because the SMC link went away, or because it is blocked inside the
 * owning devnode's IOCTL -- leaves a report that was true once and stays on
 * the taskbar forever, updating never.  A frozen charge level and a frozen
 * "plugged in" are exactly the fabricated readings this driver refuses to
 * invent from scratch, arrived at the other way round.
 *
 * Three idle intervals.  The cadence is at most NTASI_SMC_BATTERY_POLL_IDLE_MS
 * (30 s), so this tolerates two consecutive lost passes and refuses on the
 * third; anything tighter would fire on a single slow SMC round trip, and
 * anything looser leaves a stale battery on screen for longer than a user
 * takes to notice.
 */
#define NTASI_SMC_BATTERY_STALE_LIMIT_MS (3u * NTASI_SMC_BATTERY_POLL_IDLE_MS)

/*
 * True when a report last refreshed at `last_good_ms` is too old to present at
 * `now_ms`.  Both are monotonic milliseconds from the same clock.
 *
 *   last_good_ms == 0   no pass has ever refreshed it: stale.
 *   now < last_good     the clock moved backwards; refuse to call that stale,
 *                       because a spurious refusal is a battery that vanishes
 *                       off the taskbar.
 *   limit_ms == 0       staleness disabled (tests only).
 */
bool ntasi_smc_battery_report_is_stale(uint64_t last_good_ms, uint64_t now_ms,
                                       uint32_t limit_ms);

/*
 * Per-key read outcome, recorded so the driver can report *why* it refused to
 * publish a battery instead of just failing quietly.  Every field is a count
 * over one poll pass.
 */
struct ntasi_smc_battery_poll_stats {
    uint32_t attempted;
    uint32_t decoded;      /* read and accepted by the core's decoder */
    uint32_t unreadable;   /* transport refused the key */
    uint32_t width_refused;/* firmware width disagreed with the catalogue */
    uint32_t required_missing;
};

void ntasi_smc_battery_poll_stats_init(
    struct ntasi_smc_battery_poll_stats *stats);

/*
 * Record one key's outcome.  `ok` is the transport result, `firmware_size` is
 * what GET_KEY_INFO reported (0 when it was not consulted), `accepted` is what
 * ntasi_smc_battery_ingest() returned.  Keeps the bookkeeping in one place so
 * the driver's poll loop stays a straight line.
 */
void ntasi_smc_battery_poll_stats_record(
    struct ntasi_smc_battery_poll_stats *stats,
    const struct ntasi_smc_battery_key *entry, bool ok, uint8_t firmware_size,
    bool accepted);

#endif
