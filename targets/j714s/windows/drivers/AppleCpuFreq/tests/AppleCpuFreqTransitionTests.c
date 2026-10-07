/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "../AppleCpuFreqTransition.h"
struct mock { uint64_t command,time,last; unsigned writes,publishes,mode; };
static uint64_t read_cmd(void *p){struct mock *m=p;return m->command;}
static void write_cmd(void *p,uint64_t v){struct mock *m=p;m->writes++;m->last=v;m->command=m->mode==1?v|NTASI_CPUFREQ_PSTATE_BUSY:m->mode==2?3:v;}
static uint64_t now(void *p){return ((struct mock*)p)->time;}
static void pause_(void *p){((struct mock*)p)->time+=2;}
static int publish(void *p,uint32_t s){struct mock *m=p;assert(s==16);m->publishes++;return m->mode==3?-1:0;}
int main(void){
 const struct ntasi_cpufreq_transition_ops o={read_cmd,write_cmd,now,pause_,publish};
 for(unsigned mode=0;mode<6;mode++){
  struct mock m={.command=UINT64_C(0x123400000002),.mode=mode};
  unsigned state=mode==4?17:16;
  if(mode==5)m.command|=NTASI_CPUFREQ_PSTATE_BUSY;
  int s=ntasi_cpufreq_transition_apply(&o,&m,&ntasi_cpufreq_params_single,state,2,17,2000);
  int expected[]={NTASI_CPUFREQ_TRANSITION_OK,NTASI_CPUFREQ_TRANSITION_TIMEOUT,NTASI_CPUFREQ_TRANSITION_READBACK,NTASI_CPUFREQ_TRANSITION_FIRMWARE,NTASI_CPUFREQ_TRANSITION_RANGE,NTASI_CPUFREQ_TRANSITION_BUSY};
  assert(s==expected[mode]);assert(m.publishes==(unsigned)(mode==0||mode==3));
  assert(m.writes==(unsigned)(mode<4));
  if(mode<4)assert(m.last==((UINT64_C(0x123400000002)&~UINT64_C(31))|16|NTASI_CPUFREQ_PSTATE_SET));
 }
 struct mock m={.command=16};assert(!ntasi_cpufreq_transition_apply(&o,&m,&ntasi_cpufreq_params_single,16,2,17,2000));assert(!m.writes&&m.publishes==1);
 uint64_t v=0;assert(!ntasi_cpufreq_t6050_pmp_encode(UINT64_MAX,16,&v));assert(v==(UINT64_C(0x000fffff00000000)|(UINT64_C(1)<<61)|14));assert(ntasi_cpufreq_t6050_pmp_encode(0,1,&v));
 puts("DVFS completion, bounds, firmware publication and timeout cases PASS");
}
