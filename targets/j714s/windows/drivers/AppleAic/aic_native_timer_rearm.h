/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_NATIVE_TIMER_REARM_H
#define NTASI_AIC_NATIVE_TIMER_REARM_H
#include <stdbool.h>
#include <stdint.h>
enum ntasi_timer_rearm_action {
    NTASI_TIMER_REARM_WAIT,
    NTASI_TIMER_REARM_RELEASE,
    NTASI_TIMER_REARM_UNMASK,
};
/* Called only while the FIQ bridge owns IMASK. An overdue newly programmed
 * deadline is a real timer level; it must be allowed to fire. The unchanged
 * serviced level stays quenched. Never restore a disabled or unadmitted line.
 */
static inline enum ntasi_timer_rearm_action ntasi_timer_rearm_decide(
    uint32_t ctl, bool line_enabled, uint64_t previous, uint64_t current)
{
    if ((ctl & 3u) != 3u) return NTASI_TIMER_REARM_RELEASE;
    if (!line_enabled || current == previous) return NTASI_TIMER_REARM_WAIT;
    return NTASI_TIMER_REARM_UNMASK;
}
#endif
