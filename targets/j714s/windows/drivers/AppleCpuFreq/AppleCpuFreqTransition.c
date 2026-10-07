/* SPDX-License-Identifier: MIT */
#include "AppleCpuFreqTransition.h"
static int wait_idle(const struct ntasi_cpufreq_transition_ops *o, void *ctx,
                     uint32_t timeout, uint64_t *command)
{
    uint64_t start=o->now_us(ctx);
    do {
        *command=o->read_command(ctx);
        if (!ntasi_cpufreq_pstate_busy(*command)) return 0;
        if (o->now_us(ctx)-start>=timeout) return -1;
        o->pause(ctx);
    } while (1);
}
int ntasi_cpufreq_transition_apply(const struct ntasi_cpufreq_transition_ops *o,
    void *ctx, const struct ntasi_cpufreq_pstate_params *params, uint32_t state,
    uint32_t first, uint32_t count, uint32_t timeout)
{
    uint64_t command, encoded;
    if (!o || !params || !o->read_command || !o->write_command ||
        !o->now_us || !o->pause || !o->publish_completed || !timeout || !count)
        return NTASI_CPUFREQ_TRANSITION_ARGUMENT;
    if (state<first || state>=count ||
        ntasi_cpufreq_pstate_encode(params,0,state,count,&encoded))
        return NTASI_CPUFREQ_TRANSITION_RANGE;
    if (wait_idle(o,ctx,timeout,&command)) return NTASI_CPUFREQ_TRANSITION_BUSY;
    if (ntasi_cpufreq_pstate_needs_switch(params,command,state)) {
        if (ntasi_cpufreq_pstate_encode(params,command,state,count,&encoded))
            return NTASI_CPUFREQ_TRANSITION_RANGE;
        o->write_command(ctx,encoded);
        if (wait_idle(o,ctx,timeout,&command)) return NTASI_CPUFREQ_TRANSITION_TIMEOUT;
        if (ntasi_cpufreq_pstate_decode(params,command)!=state)
            return NTASI_CPUFREQ_TRANSITION_READBACK;
    }
    /* Firmware notification is required even when ACC already has the
     * requested state: a newly attached owner must synchronize PMP. */
    if (o->publish_completed(ctx,state)) return NTASI_CPUFREQ_TRANSITION_FIRMWARE;
    return NTASI_CPUFREQ_TRANSITION_OK;
}
int ntasi_cpufreq_t6050_pmp_encode(uint64_t previous,uint32_t state,uint64_t *out)
{
    if (!out || state<2 || state>31) return -1;
    *out=(previous & UINT64_C(0x000fffff00000000)) |
         (UINT64_C(1)<<61) | (state-2);
    return 0;
}
