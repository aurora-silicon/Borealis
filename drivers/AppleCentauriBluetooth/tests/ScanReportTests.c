#include "../CentauriBluetoothHci.h"
#include <assert.h>
#include <string.h>
#include <stdlib.h>
static void report(unsigned char *p,unsigned type,unsigned payload)
{
    memset(p,0x55,24+payload);p[0]=(unsigned char)type;p[1]=(unsigned char)(type>>8);
    p[9]=0x81;p[10]=0x62;p[23]=(unsigned char)payload;
}
int main(void)
{
    unsigned char p[64],before[64];CEN_BT_REPORT_COUNTS c;
    memset(p,0,sizeof(p));p[0]=0x3e;p[1]=sizeof(p)-2;p[2]=0x0d;p[3]=2;
    report(p+4,0x2518,5);report(p+33,0x13,7);memcpy(before,p,sizeof(p));
    c=CenBtNormalizeScanReports(p,sizeof(p));
    assert(c.Reports==2 && c.PhyFixed==2 && c.ScanResponseFixed==1 && !c.Truncated);
    assert(p[4]==0x1a && p[5]==0x25 && p[33]==0x13);
    assert(p[13]==1 && p[14]==2 && p[42]==1 && p[43]==2);
    before[4]=p[4];before[13]=p[13];before[14]=p[14];before[42]=p[42];before[43]=p[43];
    assert(!memcmp(p,before,sizeof(p)));
    c=CenBtNormalizeScanReports(p,sizeof(p));assert(c.Reports==2&&!c.PhyFixed&&!c.ScanResponseFixed);
    p[1]--;memcpy(before,p,sizeof(p));c=CenBtNormalizeScanReports(p,sizeof(p));assert(!c.Reports&&!memcmp(p,before,sizeof(p)));
    p[1]++;p[2]=0x02;memcpy(before,p,sizeof(p));c=CenBtNormalizeScanReports(p,sizeof(p));assert(!c.Reports&&!memcmp(p,before,sizeof(p)));
    for(unsigned n=0;n<64;n++) {
        unsigned char *q=malloc(n?n:1);assert(q);memcpy(q,p,n);
        if(n>=4){q[0]=0x3e;q[1]=(unsigned char)(n-2);q[2]=0x0d;q[3]=255;}
        c=CenBtNormalizeScanReports(q,n);assert(c.Reports<=2);free(q);
    }
    c=CenBtNormalizeScanReports(NULL,64);assert(!c.Reports);
    return 0;
}
