/* SPDX-License-Identifier: MIT */
/* Register-level reset/drain acceptance model; no physical device access. */
#include "CentauriPcieCore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s\n",__LINE__,#x);exit(2);}}while(0)
struct model {uint32_t cfg[4][1024],port[4096],phy,pad;unsigned down,reset,flr,writes;const char *fault;};
static int readio(void *p,enum cen_pcie_space s,unsigned f,uint32_t off,unsigned width,uint32_t *v) {
    struct model *m=p;uint32_t value;
    CHECK((width==2 || width==4) && !(off&(width-1)));
    if(s==CEN_ECAM) {
        CHECK(f<4 && off<4096);CHECK(f==3 || !m->down);
        value=m->cfg[f][off/4];
        if(f<3 && off==0x10 && value==0xffffffff)value=0xffff0004;
        if(f<3 && off==0x14 && value==0xffffffff && !strcmp(m->fault,"bar-high-mask"))value=0xfffffffe;
        if(f==3 && off==0x728)value=m->down?0x14:0x11;
        if(f<3 && off==0x84 && !strcmp(m->fault,"no-flr"))value=0;
        if(f<3 && (off&~3u)==0x88 && !strcmp(m->fault,"pending"))value|=0x00200000;
    } else if(s==CEN_PORT) {
        CHECK(off<0x4000);value=m->port[off/4];
        if(off==0x88)value=0;
        if(off==0x208)value=m->down?0x40:0;
        if(off==0x804)value=m->down?0:1;
        if(off==0xa8)value=m->down?0x10000:0;
        if(off==0x820)value=0;
        if(off==0x804 && !strcmp(m->fault,"link"))value=0;
    } else if(s==CEN_PHY) {
        value=m->phy;
        if(value&1)value|=4;
        if(value&2)value|=8;
        if(!strcmp(m->fault,"phy"))value&=~4u;
    } else value=m->pad;
    *v=width==2?(value>>((off&2)*8))&0xffff:value;return 0;
}
static int writeio(void *p,enum cen_pcie_space s,unsigned f,uint32_t off,unsigned width,uint32_t v) {
    struct model *m=p;uint32_t *reg;
    m->writes++;printf("{\"event\":\"write\",\"space\":%u,\"function\":%u,\"offset\":%u,\"width\":%u,\"value\":%u}\n",s,f,off,width,v);
    if(!strcmp(m->fault,"io") && s==CEN_PORT && off==0x800)return -1;
    if(s==CEN_ECAM){CHECK(f==3 || !m->down);reg=&m->cfg[f][off/4];if(f<3 && off==0x88 && width==2 && (v&0x8000))m->flr++;
        if(f==3 && off==0x20 && !strcmp(m->fault,"window-readback"))return 0;
        if(f==1 && off==0xa4 && !strcmp(m->fault,"msi-readback"))return 0;
        if(f==1 && off==0x10 && v==0x80200004 && !strcmp(m->fault,"bar-readback"))return 0;
    }
    else if(s==CEN_PORT)reg=&m->port[off/4];
    else if(s==CEN_PHY)reg=&m->phy;
    else {reg=&m->pad;if((v&15)==2){m->down=1;m->reset++;}else if((v&15)==3)m->down=0;}
    if(width==2){unsigned shift=(off&2)*8;*reg=(*reg&~(0xffffu<<shift))|(v<<shift);}else *reg=v;
    return 0;
}
static void delay(void *p,unsigned us){(void)p;(void)us;}
int main(int argc,char **argv) {
    struct model *m=calloc(1,sizeof(*m));struct cen_pcie p={0};
    struct cen_pcie_io io={m,readio,writeio,delay};unsigned i,before;int result;
    CHECK(argc==2 && m);m->fault=argv[1];m->pad=3;
    m->cfg[3][0]=0x100c106b;m->cfg[3][0x34/4]=0x80;
    m->cfg[3][0x80/4]=0x10;m->cfg[3][0x90/4]=0x00100000;
    for(i=0;i<3;i++) {
        m->cfg[i][0]=((0x1900+i+(i!=0))<<16)|0x106b;
        m->cfg[i][0x10/4]=0x80000004+i*0x200000;
        m->cfg[i][0x34/4]=0x40;m->cfg[i][0x40/4]=0x8001;
        m->cfg[i][0x80/4]=0xa010;m->cfg[i][0x84/4]=0x10000000;
        m->cfg[i][0xa0/4]=0x00800005;
    }
    if(!strcmp(m->fault,"identity"))m->cfg[3][0]=0;
    if(!strcmp(m->fault,"cap-loop"))m->cfg[0][0x40/4]=0x4001;
    if(!strcmp(m->fault,"gpio"))m->pad|=1u<<21;
    result=cen_pcie_init(&p,&io);
    if(!strcmp(m->fault,"identity") || !strcmp(m->fault,"gpio") || !strcmp(m->fault,"cap-loop") ||
       !strcmp(m->fault,"bar-high-mask") || !strcmp(m->fault,"window-readback"))CHECK(result!=0);
    else {
        CHECK(result==0);result=cen_pcie_cycle(&p);
        if(!strcmp(m->fault,"phy") || !strcmp(m->fault,"link") || !strcmp(m->fault,"io")) {
            CHECK(result!=0 && p.failed);
            if(!strcmp(m->fault,"link")) {
                CHECK(!m->down);m->fault="success";before=m->reset;
                CHECK(cen_pcie_quiet(&p,-1)==0 && m->down && m->reset==before+1);
            }
        }
        else {
            CHECK(result==0 && m->reset==1 && !m->down);
            if(!strcmp(m->fault,"bar-readback"))m->cfg[1][0x10/4]=0x88000004;
            for(i=0;i<3;i++) {
                result=cen_pcie_prepare(&p,i,0x20000000+i*0x400);
                if(i==1 && (!strcmp(m->fault,"msi-readback") || !strcmp(m->fault,"bar-readback"))) {
                    CHECK(result!=0 && !(m->cfg[i][1]&4));goto done;
                }
                CHECK(result==0);
            }
            before=m->reset;result=cen_pcie_quiet(&p,1);
            if(!strcmp(m->fault,"no-flr") || !strcmp(m->fault,"pending"))CHECK(result!=0 && m->flr==0);
            else CHECK(result==0 && m->flr==1 && (m->cfg[2][1]&4));
            CHECK(m->reset==before);CHECK(cen_pcie_quiet(&p,-1)==0 && m->down);
        }
    }
done:
    printf("{\"case\":\"%s\",\"result\":\"passed\",\"writes\":%u,\"resets\":%u,\"flr\":%u}\n",argv[1],m->writes,m->reset,m->flr);
    free(m);return 0;
}
