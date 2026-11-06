/* SPDX-License-Identifier: MIT */
/* Offline endpoint model. It has no device/serial/network access. */
#include "CentauriPlatformCore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(2); } } while (0)
struct block { struct cen_memory m; void *allocation; int live; };
struct model {
    struct block blocks[128];
    unsigned allocations, frees, writes, messages, barriers, prepares, cycles;
    unsigned quiet_one, quiet_all;
    uint64_t next_pa, context, rings[6];
    uint32_t bar[3][0xa000 / 4], pci[3][0x1000 / 4], dart[0x20000 / 4];
    const char *fault;
    unsigned command_written;
};
static uint16_t u16(const void *p) { const unsigned char *b=p; return (uint16_t)(b[0]|b[1]<<8); }
static uint32_t u32(const void *p) { const unsigned char *b=p; return b[0]|(uint32_t)b[1]<<8|(uint32_t)b[2]<<16|(uint32_t)b[3]<<24; }
static uint64_t u64(const void *p) { return u32(p)|(uint64_t)u32((const char *)p+4)<<32; }
static void p16(void *p, unsigned v) { unsigned char *b=p;b[0]=(unsigned char)v;b[1]=(unsigned char)(v>>8); }
static void p32(void *p, uint32_t v) { unsigned char *b=p;unsigned i;for(i=0;i<4;i++)b[i]=(unsigned char)(v>>(8*i)); }
static void *physical(struct model *m, uint64_t pa, size_t size) {
    unsigned i;
    for (i=0;i<m->allocations;i++) {
        struct block *b=&m->blocks[i];
        if(b->live && pa>=b->m.pa && pa-b->m.pa<=b->m.size && size<=b->m.size-(pa-b->m.pa))
            return (char *)b->m.va+(size_t)(pa-b->m.pa);
    }
    return NULL;
}
/* Walk what was actually installed in DART, never the driver's bookkeeping. */
static void *dma(struct model *m, uint64_t addr, size_t size) {
    uint64_t rootpa=(uint64_t)(m->dart[0x1400/4]&~3u)<<12;
    uint64_t *root=physical(m,rootpa,CEN_CORE_PAGE), *leaf, pte, pa;
    if(!root || m->dart[0x1000/4]!=1 || size>CEN_CORE_PAGE-(addr&0x3fff))return NULL;
    pte=root[(addr>>25)&2047];
    if(!(pte&1))return NULL;
    leaf=physical(m,(pte&UINT64_C(0x3ffffffc00))<<4,CEN_CORE_PAGE);
    if(!leaf)return NULL;
    pte=leaf[(addr>>14)&2047];
    if((pte&UINT64_C(0xfff0000000001))!=UINT64_C(0xfff0000000001))return NULL;
    pa=((pte&UINT64_C(0x3ffffffc00))<<4)+(addr&0x3fff);
    return physical(m,pa,size);
}
static int alloc_mem(void *p,size_t size,struct cen_memory *out) {
    struct model *m=p;struct block *b;
    if(m->allocations==128 || !strcmp(m->fault,"allocation"))return -1;
    b=&m->blocks[m->allocations++];
    b->allocation=aligned_alloc(CEN_CORE_PAGE,size+CEN_CORE_PAGE);CHECK(b->allocation);
    b->m.va=b->allocation;
    if(!strcmp(m->fault,"va-alignment"))b->m.va=(char *)b->allocation+8;
    b->m.pa=m->next_pa;m->next_pa+=size+CEN_CORE_PAGE;b->m.size=size;b->m.token=b;b->live=1;
    if(!strcmp(m->fault,"overlap") && m->allocations>1)b->m.pa=m->blocks[0].m.pa;
    if(!strcmp(m->fault,"alignment"))b->m.pa++;
    if(!strcmp(m->fault,"pa-width"))b->m.pa=UINT64_C(1)<<43;
    *out=b->m;return 0;
}
static void free_mem(void *p,struct cen_memory *mem) {
    struct model *m=p;struct block *b=mem->token;
    CHECK(b && b->live);b->live=0;free(b->allocation);m->frees++;
    printf("{\"event\":\"free\",\"pa\":%llu,\"size\":%zu}\n",(unsigned long long)mem->pa,mem->size);
}
static int read_reg(void *p,enum cen_space space,unsigned fn,uint32_t reg,uint32_t *v) {
    struct model *m=p;
    if(fn>2 || reg%4)return -1;
    if(space==CEN_DART) {
        if(reg>=0x20000)return -1;
        if(reg==0x80 && (!strcmp(m->fault,"busy-pre") ||
            (!strcmp(m->fault,"busy-after") && m->command_written))) {*v=0x80000000;return 0;}
        *v=m->dart[reg/4];
    } else if(space==CEN_PCI) {if(reg>=0x1000)return -1;*v=m->pci[fn][reg/4];}
    else {if(reg>=0xa000)return -1;*v=m->bar[fn][reg/4];}
    return 0;
}
static int write_reg(void *p,enum cen_space space,unsigned fn,uint32_t reg,uint32_t v) {
    struct model *m=p;unsigned char *b,*h,*d,*payload;unsigned len,id,head;
    uint64_t address;
    if(fn>2 || reg%4)return -1;
    m->writes++;
    printf("{\"event\":\"write32\",\"space\":%u,\"function\":%u,\"offset\":%u,\"value\":%u}\n",(unsigned)space,fn,reg,v);
    if(space==CEN_DART) {
        if(reg>=0x20000)return -1;
        if(reg==0x80) {CHECK(v==0x8100);m->command_written++;m->dart[reg/4]=0;}
        else m->dart[reg/4]=v;
        return 0;
    }
    if(space==CEN_PCI) {if(reg>=0x1000)return -1;m->pci[fn][reg/4]=v;return 0;}
    if(reg>=0xa000)return -1;
    m->bar[fn][reg/4]=v;
    if(fn)return 0;
    if(reg==0x9000 && m->bar[0][0x8000/4]==0) {
        address=m->bar[0][0x8044/4]|(uint64_t)m->bar[0][0x8048/4]<<32;
        d=dma(m,address,32);CHECK(d && m->bar[0][0x804c/4]==32);
        b=dma(m,u64(d),0x30);CHECK(b && !memcmp(b+0x20,"rkosftab",8));
        CHECK(u32(d+8)==0x1000 && u32(d+12)==0 && u64(d+16)==0 && u64(d+24)==0);
        CHECK(m->bar[0][0x807c/4]==0x248142);
        m->bar[0][0x8040/4]=!strcmp(m->fault,"rom-timeout")?0:1;
        m->bar[0][0x8000/4]=!strcmp(m->fault,"rom")?3:4;
    } else if(reg==0x9070) {
        CHECK(v==1 && m->cycles==1 && m->prepares==4 && m->bar[0][0x8074/4]==0x62746632);
        address=m->pci[0][0xf88/4]|(uint64_t)m->pci[0][0xf8c/4]<<32;
        b=dma(m,address,0x60);CHECK(b && u32(b+0x28)==3);
        for(id=0;id<3;id++) {unsigned off=u32(b+0x34+16*id);payload=dma(m,address+off,64);CHECK(payload);memset(payload,0xc0+id,64);}
        m->bar[0][0x8000/4]=!strcmp(m->fault,"os-stage")?3:2;
    } else if(reg==0x907c) {
        if(v==1)m->bar[0][0x8050/4]=!strcmp(m->fault,"ipc-timeout")?0:1;
        else {
            CHECK(v==2);m->context=m->bar[0][0x8054/4]|(uint64_t)m->bar[0][0x8058/4]<<32;
            h=dma(m,m->context,0x78);CHECK(h && u16(h)==768 && u16(h+0x30)==1 && u16(h+0x32)==13);
            CHECK(u64(h+8)==m->context+0x68 && u16(h+0x44)==16 && u16(h+0x46)==16);
            m->bar[0][0x8050/4]=2;
        }
    } else if(reg==0x9000 && m->bar[0][0x8000/4]==2) {
        CHECK(v==m->messages+1 && v<=4);h=dma(m,m->context,0x78);CHECK(h);
        d=dma(m,u64(h+0x3c)+(v-1)*16,16);CHECK(d && u16(d+12)==v);
        len=u32(d)>>8;payload=dma(m,u64(d+4),len);CHECK(payload);
        if(!m->messages)CHECK(len==4 && !memcmp(payload,"\11\0\377\377",4));
        else {
            id=u16(payload+4);CHECK(len==0x34 && payload[0]==1 && id==(m->messages==1?4:m->messages==2?3:5));
            CHECK(payload[2]==(id==5?4:16) && payload[3]==0x40 && u16(payload+0x18)==16);
            CHECK(u16(payload+0x1a)==0xffff && u16(payload+0x1c)==id);
            m->rings[id]=u64(payload+8);
        }
        b=dma(m,u64(h+0x18),2);CHECK(b);p16(b,v);m->messages++;
    } else if(reg==0x900c) {
        CHECK(v==1 && m->messages==4);b=dma(m,m->rings[3],80);CHECK(b && u32(b)==0x4001 && u16(b+16)==64);
        b=dma(m,m->rings[4],80);CHECK(b && u32(b)==0x40001);p32(b,0x4001);p16(b+16,64);
        b[18]=!strcmp(m->fault,"cchi")?1:0;
        h=dma(m,m->context,0x78);b=dma(m,u64(h+0x18)+8,2);CHECK(b);p16(b,!strcmp(m->fault,"cchi-timeout")?0:1);
        m->bar[1][8/4]=2;m->bar[2][0x18/4]=!strcmp(m->fault,"radio")?3:2;
        for(id=0;id<3;id++) {
            head=id==0?0:id==1?2:1;
            address=m->pci[id][0xf88/4]|(uint64_t)m->pci[id][0xf8c/4]<<32;
            b=dma(m,address,64);CHECK(b && b[0]==0xc0+head);
        }
    }
    return 0;
}
static int barrier(void *p) {((struct model *)p)->barriers++;return 0;}
static void delay(void *p,unsigned ms) {(void)p;(void)ms;}
static int quiet(void *p,int fn) {struct model *m=p;if(fn<0){m->quiet_all++;return !strcmp(m->fault,"quiet-all") && m->quiet_all>1?-1:0;}m->quiet_one++;return !strcmp(m->fault,"quiet-one")?-1:0;}
static int prepare(void *p,unsigned fn,uint64_t iova) {struct model *m=p;CHECK(fn<3 && dma(m,iova,4));m->prepares++;return 0;}
static int cycle(void *p) {struct model *m=p;m->cycles++;CHECK(m->bar[0][0x8000/4]==4);if(!strcmp(m->fault,"cycle"))return -1;m->bar[0][0x8000/4]=1;return 0;}
static int authenticate(void *p,const void *fw,size_t n) {(void)fw;CHECK(n==256);return !strcmp(((struct model *)p)->fault,"authentication")?-1:0;}
static void image(unsigned char fw[256]) {
    unsigned i;const char *tags[]={"mswc","mswb","msww"};memset(fw,0,256);
    memcpy(fw+0x20,"rkosftab",8);p32(fw+0x28,1);memcpy(fw+0x30,"2ftb",4);p32(fw+0x34,0x80);p32(fw+0x38,0x60);
    memcpy(fw+0x80+0x20,"rkosftab",8);p32(fw+0x80+0x28,3);
    for(i=0;i<3;i++){unsigned char *b=fw+0x80+0x30+i*16;memcpy(b,tags[i],4);p32(b+4,0x1000+i*0x1000);p32(b+8,64);}
}
int main(int argc,char **argv) {
    struct model *m=calloc(1,sizeof(*m));struct cen_core *c=calloc(1,sizeof(*c));
    struct cen_config cfg={0x8142,0x24,CEN_CORE_PROFILE,{0x100,0x101,0x102},0,0x20000000};
    struct cen_host host={m,alloc_mem,free_mem,read_reg,write_reg,barrier,delay,quiet,prepare,cycle,authenticate};
    struct cen_dma a,b,large,reused;unsigned char fw[256];unsigned i,before;int result;
    CHECK(argc==2 && m && c);m->fault=argv[1];m->next_pa=UINT64_C(0x10000000000);
    m->dart[0]=14u<<24;m->dart[8/4]=42u<<24|40u<<16|0x203;m->dart[12/4]=19;image(fw);
    if(!strcmp(m->fault,"identity"))cfg.rid[2]=0x101;
    if(!strcmp(m->fault,"locked"))m->dart[0x200/4]=1;
    if(!strcmp(m->fault,"inherited"))m->dart[0x1400/4]=1;
    if(!strcmp(m->fault,"page-size"))m->dart[0]=12u<<24;
    result=cen_core_init(c,&host,&cfg);
    if(!strcmp(m->fault,"identity") || !strcmp(m->fault,"locked") || !strcmp(m->fault,"busy-pre") ||
       !strcmp(m->fault,"allocation") || !strcmp(m->fault,"alignment") || !strcmp(m->fault,"va-alignment") || !strcmp(m->fault,"pa-width") ||
       !strcmp(m->fault,"inherited") || !strcmp(m->fault,"page-size")) {
        CHECK(result!=0 && m->writes==0);goto done;
    }
    if(!strcmp(m->fault,"busy-after")){CHECK(result!=0 && c->phase==CEN_FAILED && m->frees==0);goto done;}
    CHECK(result==0);
    if(!strcmp(m->fault,"duplicate"))memcpy(fw+0x80+0x40,"mswc",4);
    if(!strcmp(m->fault,"sparse-overlap"))p32(fw+0x80+0x44,0x1000);
    before=m->prepares;
    result=cen_core_boot(c,fw,sizeof(fw));
    if(strcmp(m->fault,"success") && strcmp(m->fault,"quiet-one") && strcmp(m->fault,"quiet-all") && strcmp(m->fault,"unmap-busy")) {
        CHECK(result!=0 && cen_core_acquire(c,1)!=0);
        if(!strcmp(m->fault,"authentication") || !strcmp(m->fault,"duplicate") || !strcmp(m->fault,"sparse-overlap"))CHECK(m->prepares==before);
        goto done;
    }
    CHECK(result==0 && c->phase==CEN_READY && m->messages==4 && m->cycles==1);
    CHECK(cen_core_acquire(c,1)==0 && cen_core_acquire(c,1)!=0 && cen_core_acquire(c,2)==0);
    CHECK(cen_core_allocate(c,1,0x1000000,&a)==0 && cen_core_allocate(c,2,0x100000,&b)==0);
    CHECK(cen_core_allocate(c,1,0x4000000,&large)==0);
    for(i=0;i<large.size;i+=CEN_CORE_PAGE)CHECK(dma(m,large.iova+i,16)==(char *)large.va+i);
    CHECK(a.iova!=(uint64_t)(uintptr_t)a.va);
    CHECK(dma(m,a.iova,16)==a.va && dma(m,b.iova,16)==b.va);
    CHECK(cen_core_free(c,2,a.token)!=0 && cen_core_free(c,1,a.token)!=0);
    if(!strcmp(m->fault,"quiet-one")) {before=m->frees;CHECK(cen_core_quiesce(c,1)!=0 && cen_core_free(c,1,a.token)!=0 && m->frees==before);goto done;}
    CHECK(cen_core_quiesce(c,1)==0);
    if(!strcmp(m->fault,"unmap-busy")) {m->fault="busy-pre";before=m->frees;CHECK(cen_core_free(c,1,a.token)!=0 && m->frees==before);goto done;}
    CHECK(cen_core_release(c,1)!=0 && cen_core_free(c,1,a.token)==0 && cen_core_free(c,1,a.token)!=0);
    CHECK(cen_core_free(c,1,large.token)==0);
    CHECK(!dma(m,a.iova,16) && dma(m,b.iova,16)==b.va);
    CHECK(cen_core_release(c,1)==0 && cen_core_acquire(c,1)!=0);
    CHECK(cen_core_allocate(c,2,0x4000,&reused)==0 && reused.iova==a.iova && reused.token!=a.token);
    CHECK(cen_core_free(c,1,reused.token)!=0);
    CHECK(cen_core_quiesce(c,2)==0 && cen_core_free(c,2,b.token)==0 && cen_core_free(c,2,reused.token)==0 && cen_core_release(c,2)==0);
    before=m->frees;
    result=cen_core_shutdown(c);
    if(!strcmp(m->fault,"quiet-all"))CHECK(result!=0 && m->frees==before);
    else CHECK(result==0 && m->frees==m->allocations && m->dart[0x1400/4]==0 && m->dart[0x1000/4]==0);
done:
    printf("{\"case\":\"%s\",\"result\":\"passed\",\"phase\":%d,\"allocations\":%u,\"frees\":%u,\"writes\":%u,\"messages\":%u,\"barriers\":%u}\n",argv[1],c->phase,m->allocations,m->frees,m->writes,m->messages,m->barriers);
    for(i=0;i<m->allocations;i++)if(m->blocks[i].live)free(m->blocks[i].allocation);
    free(m);free(c);return 0;
}
