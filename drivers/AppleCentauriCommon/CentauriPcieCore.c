/* SPDX-License-Identifier: MIT */
/* J813 exclusive-controller reset engine. See BUS.md for ownership contract. */
#include "CentauriPcieCore.h"
#include <string.h>
static int rd(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,unsigned n,uint32_t *v) {
    return p->io.read(p->io.context,s,f,r,n,v);
}
static int wr(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,unsigned n,uint32_t v) {
    return p->io.write(p->io.context,s,f,r,n,v);
}
static int checked_write(struct cen_pcie *p,unsigned f,uint32_t reg,unsigned bytes,uint32_t value,uint32_t mask) {
    uint32_t readback;
    return wr(p,CEN_ECAM,f,reg,bytes,value) || rd(p,CEN_ECAM,f,reg,bytes,&readback) ||
        ((readback^value)&mask)?-1:0;
}
static int bridge_open(struct cen_pcie *p) {
    return checked_write(p,3,0x18,4,0x00010100,0x00ffffff) ||
        checked_write(p,3,0x20,4,0x80508000,0xfff0fff0) ||
        checked_write(p,3,0x24,4,0x0000fff0,0xfff0fff0) ||
        checked_write(p,3,4,2,6,7)?-1:0;
}
static int change(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,uint32_t clear,uint32_t set) {
    uint32_t v;if(rd(p,s,f,r,4,&v))return -1;return wr(p,s,f,r,4,(v&~clear)|set);
}
static int waitbits(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,unsigned n,uint32_t mask,uint32_t want,unsigned us) {
    uint32_t v;unsigned i;
    for(i=0;i<us;i+=100) {if(rd(p,s,f,r,n,&v))return -1;if((v&mask)==want)return 0;p->io.delay_us(p->io.context,100);}
    return -1;
}
static int cap(struct cen_pcie *p,unsigned f,unsigned id,uint16_t *out) {
    uint32_t next,v;uint64_t seen=0;*out=0;
    if(rd(p,CEN_ECAM,f,0x34,4,&next))return -1;next&=255;
    while(next) {
        uint64_t bit;
        if(next<0x40 || next>0xfc || (next&3))return -1;
        bit=UINT64_C(1)<<(next/4);if(seen&bit)return -1;seen|=bit;
        if(rd(p,CEN_ECAM,f,next,4,&v))return -1;
        if((v&255)==id){if(*out)return -1;*out=(uint16_t)next;}
        next=(v>>8)&255;
    }
    return 0;
}
static int identify(struct cen_pcie *p,unsigned f) {
    uint32_t id; if(rd(p,CEN_ECAM,f,0,4,&id))return -1;
    if(f==0)return id==0x1900106b || id==0x1901106b?0:-1;
    return id==((0x1901u+f)<<16|0x106b)?0:-1;
}
static int assign(struct cen_pcie *p,unsigned f) {
    uint32_t old,high=0,mask,high_mask=UINT32_MAX,size,command;unsigned wide;
    if(identify(p,f) || cap(p,f,1,&p->pm[f]) || cap(p,f,5,&p->msi[f]) ||
       cap(p,f,0x10,&p->pcie[f]) || !p->msi[f] || !p->pcie[f] ||
       p->pm[f]>0xf8 || p->msi[f]>0xe8 || p->pcie[f]>0xec)return -1;
    if(rd(p,CEN_ECAM,f,4,2,&command) || checked_write(p,f,4,2,command&~7u,7) || rd(p,CEN_ECAM,f,0x10,4,&old))return -1;
    if(old&1 || ((old&6)!=0 && (old&6)!=4))return -1;wide=(old&6)==4;
    if(wide && rd(p,CEN_ECAM,f,0x14,4,&high))return -1;
    if(wr(p,CEN_ECAM,f,0x10,4,UINT32_MAX) || (wide && wr(p,CEN_ECAM,f,0x14,4,UINT32_MAX)) ||
       rd(p,CEN_ECAM,f,0x10,4,&mask) || (wide && rd(p,CEN_ECAM,f,0x14,4,&high_mask)))return -1;
    /* Restore the probe before validating or assigning the owned aperture. */
    if(wr(p,CEN_ECAM,f,0x10,4,old) || (wide && wr(p,CEN_ECAM,f,0x14,4,high)))return -1;
    size=~(mask&~15u)+1;
    if(high_mask!=UINT32_MAX || (mask&15)!=(old&15) || !size || (size&(size-1)) ||
       size>0x200000 || size<(f?0x4000u:0x10000u))return -1;
    p->bars[f][0]=(0x80000000u+f*0x200000u)|(old&15);p->bars[f][1]=0;p->bar_size[f]=size;
    if(checked_write(p,f,0x10,4,p->bars[f][0],UINT32_MAX) ||
       (wide && checked_write(p,f,0x14,4,0,UINT32_MAX)) || checked_write(p,f,4,2,2,7))return -1;
    return 0;
}
int cen_pcie_init(struct cen_pcie *p,const struct cen_pcie_io *io) {
    uint32_t id,link;uint16_t exp;
    if(!p || !io || !io->read || !io->write || !io->delay_us || p->ready)return -1;
    p->io=*io;
    if(rd(p,CEN_ECAM,3,0,4,&id) || id!=0x100c106b || rd(p,CEN_PAD,0,0,4,&p->pad) ||
       (p->pad&(1u<<21)) || cap(p,3,0x10,&exp) || !exp ||
       rd(p,CEN_ECAM,3,exp+0x12,2,&link))return -1;
    link=(link>>4)&63;if(!link || link>16)return -1;p->lanes=(1u<<link)-1;
    if(identify(p,0) || cap(p,0,1,&p->pm[0]) || cap(p,0,5,&p->msi[0]) ||
       cap(p,0,0x10,&p->pcie[0]) || !p->msi[0] || !p->pcie[0])return -1;
    /* This bus, not pci.sys, owns buses 0/1 and the 32-bit memory aperture. */
    p->link_up=1;
    if(checked_write(p,3,4,2,0,7) || bridge_open(p) || assign(p,0))return -1;
    p->ready=1;return 0;
}
#define DO(x) do {if((x)){p->failed=1;return -1;}}while(0)
static int clamp(struct cen_pcie *p) {
    unsigned f;uint32_t command;
    if(p->clamped)goto verify;
    for(f=0;p->link_up && f<3;f++)if(!identify(p,f)) {
        DO(rd(p,CEN_ECAM,f,4,2,&command));DO(checked_write(p,f,4,2,command&~4u,4));
    }
    DO(change(p,CEN_PORT,0,0x800,0,0x100));DO(wr(p,CEN_PORT,0,0x88,4,0x11));
    /* PME/L2 acknowledgement is advisory; PERST and link-down are mandatory. */
    (void)waitbits(p,CEN_PORT,0,0x88,4,1,0,500000);
    p->link_up=0;
    DO(checked_write(p,3,4,2,0,7));DO(checked_write(p,3,0x18,4,0,0x00ffffff));
    DO(change(p,CEN_PHY,0,0,0x80000000u,0));
    DO(wr(p,CEN_PAD,0,0,4,(p->pad&~15u)|2));p->clamped=1;
verify:
    DO(waitbits(p,CEN_PAD,0,0,4,15,2,1000));
    DO(waitbits(p,CEN_PORT,0,0x804,4,4,0,50000));
    DO(waitbits(p,CEN_PORT,0,0x820,4,0x1ff,0,100000));
    DO(change(p,CEN_PORT,0,0x13c,0,0x100));
    DO(waitbits(p,CEN_ECAM,3,0x728,4,0x3f,0x14,200000));
    DO(waitbits(p,CEN_PORT,0,0x208,4,0x1000,0,200000));
    return 0;
}
int cen_pcie_cycle(struct cen_pcie *p) {
    static const uint32_t reset[][2]={{0x88,0x110},{0x100,UINT32_MAX},{0x148,UINT32_MAX},
        {0x210,UINT32_MAX},{0x80,0},{0x84,0},{0x104,0xfffffff0},{0x124,0x100},
        {0x16c,0},{0x13c,0},{0x800,0x00100100},{0x808,0x001001ff},{0x82c,0x00010000}};
    static const uint32_t tune[][2]={{0x130,0x03020000},{0x140,0x10},{0x144,0x00253770},{0x21c,0},{0x834,0},{0x83c,0}};
    unsigned i;
    if(!p || !p->ready || p->failed)return -1;
    DO(clamp(p));DO(waitbits(p,CEN_PORT,0,0xa8,4,3,0,10000));
    DO(change(p,CEN_PORT,0,0x82c,0,1u<<24));
    DO(waitbits(p,CEN_PORT,0,0xa8,4,p->lanes<<16,p->lanes<<16,20000));
    DO(change(p,CEN_PORT,0,0x82c,0,1u<<16));p->io.delay_us(p->io.context,10);
    DO(change(p,CEN_PORT,0,0x82c,1,0));p->io.delay_us(p->io.context,10);
    DO(change(p,CEN_PORT,0,0x82c,1u<<24,0));DO(change(p,CEN_PORT,0,0x13c,0x100,0));
    DO(change(p,CEN_PHY,0,0,0x80000000u,0));
    DO(change(p,CEN_PHY,0,0,0x400,0));DO(change(p,CEN_PHY,0,0,0x200,0));
    DO(change(p,CEN_PHY,0,0,0,0x10));DO(change(p,CEN_PHY,0,0,1,0));DO(change(p,CEN_PHY,0,0,2,0));
    DO(wr(p,CEN_PORT,0,0x100,4,UINT32_MAX));DO(change(p,CEN_PORT,0,0x800,1,0));
    DO(waitbits(p,CEN_PORT,0,0x804,4,1,0,200000));
    DO(change(p,CEN_PHY,0,0,0x80000000u,0));
    for(i=0;i<sizeof(reset)/sizeof(reset[0]);i++)DO(wr(p,CEN_PORT,0,reset[i][0],4,reset[i][1]));
    for(i=0;i<16;i++)DO(wr(p,CEN_PORT,0,0x3000+4*i,4,0));
    for(i=0;i<256;i++)DO(wr(p,CEN_PORT,0,0x3800+4*i,4,0));
    for(i=0;i<sizeof(tune)/sizeof(tune[0]);i++)DO(wr(p,CEN_PORT,0,tune[i][0],4,tune[i][1]));
    DO(change(p,CEN_PORT,0,0x800,0,1));p->io.delay_us(p->io.context,10);
    DO(change(p,CEN_PHY,0,0,0,1));DO(waitbits(p,CEN_PHY,0,0,4,4,4,50000));
    DO(change(p,CEN_PHY,0,0,0,2));DO(waitbits(p,CEN_PHY,0,0,4,8,8,50000));
    DO(change(p,CEN_PHY,0,0,0x10,0));p->io.delay_us(p->io.context,100);
    DO(change(p,CEN_PHY,0,0,0,0x200));DO(change(p,CEN_PHY,0,0,0,0x400));p->io.delay_us(p->io.context,100);
    DO(change(p,CEN_PORT,0,0x82c,0,1));
    p->clamped=0; /* A write may take effect even if its transport reports an error. */
    DO(wr(p,CEN_PAD,0,0,4,(p->pad&~15u)|3));
    p->io.delay_us(p->io.context,100);DO(waitbits(p,CEN_PORT,0,0xa8,4,3,0,20000));
    DO(change(p,CEN_PORT,0,0x82c,1u<<16,0));DO(waitbits(p,CEN_PORT,0,0x804,4,1,1,200000));
    DO(change(p,CEN_PORT,0,0x800,0x100,0));
    {uint32_t v;DO(rd(p,CEN_ECAM,3,0x8bc,4,&v));DO(wr(p,CEN_ECAM,3,0x8bc,4,v^1));}
    DO(change(p,CEN_ECAM,3,0x80,0,0x400));DO(change(p,CEN_PHY,0,0,0,0x80000000u));
    DO(change(p,CEN_PORT,0,0x80,0,1));DO(waitbits(p,CEN_ECAM,3,0x728,4,0x3f,0x11,2000000));
    p->io.delay_us(p->io.context,100000);
    DO(bridge_open(p));p->link_up=1;
    DO(assign(p,0));return 0;
}
int cen_pcie_prepare(struct cen_pcie *p,unsigned f,uint64_t address) {
    uint32_t flags,command;uint16_t m;
    if(!p || !p->ready || p->failed || p->clamped || f>2 || address>UINT64_C(0xffffffff))return -1;
    DO(assign(p,f));m=p->msi[f];DO(rd(p,CEN_ECAM,f,m+2,2,&flags));
    if(!(flags&0x80))return -1;
    DO(checked_write(p,f,m+2,2,flags&~0x71u,0x71));
    DO(checked_write(p,f,m+4,4,(uint32_t)address,UINT32_MAX));DO(checked_write(p,f,m+8,4,0,UINT32_MAX));
    DO(checked_write(p,f,m+12,2,0,0xffff));DO(checked_write(p,f,m+2,2,(flags&~0x70u)|1,0x71));
    if(p->pm[f]){DO(wr(p,CEN_ECAM,f,p->pm[f]+4,2,0));p->io.delay_us(p->io.context,10000);}
    DO(rd(p,CEN_ECAM,f,4,2,&command));DO(checked_write(p,f,4,2,command|6,7));return 0;
}
int cen_pcie_quiet(struct cen_pcie *p,int function) {
    unsigned f;uint32_t capabilities,control,flags;uint16_t exp;
    if(!p || !p->ready)return -1;
    if(function<0)return clamp(p);
    f=(unsigned)function;if(f<1 || f>2 || p->failed || p->clamped || identify(p,f))return -1;
    exp=p->pcie[f];if(!exp || rd(p,CEN_ECAM,f,exp+4,4,&capabilities) || !(capabilities&(1u<<28)))return -1;
    DO(rd(p,CEN_ECAM,f,4,2,&control));DO(wr(p,CEN_ECAM,f,4,2,control&~4u));
    if(p->msi[f]){DO(rd(p,CEN_ECAM,f,p->msi[f]+2,2,&flags));DO(wr(p,CEN_ECAM,f,p->msi[f]+2,2,flags&~1u));}
    DO(waitbits(p,CEN_ECAM,f,exp+10,2,0x20,0,1000000));
    DO(rd(p,CEN_ECAM,f,exp+8,2,&control));DO(wr(p,CEN_ECAM,f,exp+8,2,control|0x8000));
    p->io.delay_us(p->io.context,100000);DO(identify(p,f));
    DO(waitbits(p,CEN_ECAM,f,4,2,4,0,100000));return 0;
}
#undef DO
