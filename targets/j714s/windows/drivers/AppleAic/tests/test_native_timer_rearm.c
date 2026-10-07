/* SPDX-License-Identifier: MIT */
#include "../aic_native_timer_rearm.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    /* Captured stalled BSP: changed CNTV deadline, enabled+masked+expired. */
    assert(ntasi_timer_rearm_decide(7,true,0x1034f60534ull,0x1035109214ull)==NTASI_TIMER_REARM_UNMASK);
    /* EOI before CVAL write must retain ownership for the idle boundary. */
    assert(ntasi_timer_rearm_decide(7,true,100,100)==NTASI_TIMER_REARM_WAIT);
    assert(ntasi_timer_rearm_decide(3,true,100,101)==NTASI_TIMER_REARM_UNMASK);
    assert(ntasi_timer_rearm_decide(7,true,100,101)==NTASI_TIMER_REARM_UNMASK);
    assert(ntasi_timer_rearm_decide(7,false,100,101)==NTASI_TIMER_REARM_WAIT);
    for(unsigned ctl=0;ctl<8;ctl++)for(unsigned on=0;on<2;on++) {
        enum ntasi_timer_rearm_action a=ntasi_timer_rearm_decide(ctl,on,100,101);
        if((ctl&3)!=3) assert(a==NTASI_TIMER_REARM_RELEASE);
        else if(!on) assert(a==NTASI_TIMER_REARM_WAIT);
        else assert(a==NTASI_TIMER_REARM_UNMASK);
        if((ctl&3)==3)assert(ntasi_timer_rearm_decide(ctl,on,100,100)==NTASI_TIMER_REARM_WAIT);
    }
    assert(ntasi_timer_rearm_decide(3,true,UINT64_MAX,0)==NTASI_TIMER_REARM_UNMASK);
    puts("native timer rearm regression cases passed");
}
