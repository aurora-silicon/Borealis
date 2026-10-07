/* SPDX-License-Identifier: MIT */
#include "../CentauriWifiRxCore.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define READY (1u<<7)
#define EXT (1u<<24)
int main(void)
{
    uint8_t buffer[4096]={0}, ethernet[60], delivered[60];
    for (unsigned i=0;i<sizeof(ethernet);i++) ethernet[i]=(uint8_t)(i+1);
    struct cen_wifi_rx_frame frame={123,456};
    memcpy(buffer+2,ethernet,sizeof(ethernet));
    assert(CenWifiRxFrame(buffer,sizeof(buffer),62,READY|(2u<<12),&frame));
    assert(frame.Offset==2&&frame.Length==60);
    memcpy(delivered,buffer+frame.Offset,frame.Length);
    assert(!memcmp(delivered,ethernet,sizeof(ethernet)));
    memset(buffer,0,sizeof(buffer));buffer[2]=32;
    memcpy(buffer+32,ethernet,sizeof(ethernet));
    assert(CenWifiRxFrame(buffer,sizeof(buffer),62,READY|EXT|(2u<<12),&frame));
    assert(frame.Offset==32&&frame.Length==60&&frame.Offset+frame.Length>62);
    memcpy(delivered,buffer+frame.Offset,frame.Length);
    assert(!memcmp(delivered,ethernet,sizeof(ethernet)));
    const struct {size_t capacity;uint32_t length,footer;unsigned offset;} bad[]={
        {4096,62,EXT|(2u<<12),32}, {4096,13,READY,0},
        {4096,28,READY|(15u<<12),0}, {4096,4097,READY,0},
        {3,62,READY|EXT,0}, {4096,60,READY|EXT,4097},
        {4096,60,READY|EXT,4037}, {0,0,READY,0}
    };
    for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){
        buffer[2]=(uint8_t)bad[i].offset;buffer[3]=(uint8_t)(bad[i].offset>>8);
        frame=(struct cen_wifi_rx_frame){123,456};
        assert(!CenWifiRxFrame(buffer,bad[i].capacity,bad[i].length,bad[i].footer,&frame));
        assert(frame.Offset==123&&frame.Length==456);
    }
    buffer[2]=0;buffer[3]=0;
    assert(CenWifiRxFrame(buffer,sizeof(buffer),4096,READY|EXT,&frame)&&frame.Length==4096);
    assert(CenWifiRxFrame(buffer,sizeof(buffer),4096,READY|(15u<<12),&frame)&&frame.Offset==15&&frame.Length==4081);
    assert(!CenWifiRxFrame(NULL,4096,60,READY,&frame));
    assert(!CenWifiRxFrame(buffer,4096,60,READY,NULL));
    uint32_t seed=1;
    for(unsigned i=0;i<100000;i++){
        seed=seed*1664525u+1013904223u;uint32_t length=seed%5000;
        seed=seed*1664525u+1013904223u;uint32_t footer=seed;
        seed=seed*1664525u+1013904223u;size_t capacity=seed%4097;
        buffer[2]=(uint8_t)seed;buffer[3]=(uint8_t)(seed>>8);
        if(CenWifiRxFrame(buffer,capacity,length,footer,&frame)){
            assert(footer&READY);assert(frame.Length>=14);
            assert(frame.Offset<=capacity&&frame.Length<=capacity-frame.Offset);
            assert(frame.Length==length-((footer>>12)&15));
        }
    }
    puts("PASS: legacy/native27 Ethernet delivery, deliverable-bit filtering, padding, exact boundaries and 100000 bounded malformed completions");
}
