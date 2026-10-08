/* SPDX-License-Identifier: MIT */
#include "CentauriBluetoothHci.h"
/* Port of AppleBcmBtFixupLeExtAdvReportPhy (working M2 Windows transport),
 * also requested by Linux btcentauri's HCI_QUIRK_FIXUP_LE_EXT_ADV_REPORT_PHY.
 * The scan-response bit correction follows btcentauri.c:cen_fixup_scan_response
 * for N1 firmware27. No BCM-specific capability stripping applies here. */
CEN_BT_REPORT_COUNTS CenBtNormalizeScanReports(uint8_t *Data,size_t Length)
{
    CEN_BT_REPORT_COUNTS counts={0,0,0,0};size_t offset=4;uint8_t remaining;
    if(!Data || Length<4 || Data[0]!=0x3e || Data[2]!=0x0d ||
       (size_t)Data[1]!=Length-2)return counts;
    remaining=Data[3];
    while(remaining--) {
        uint8_t bytes;uint16_t type;
        if(Length-offset<24){counts.Truncated=1;break;}
        bytes=Data[offset+23];
        if((size_t)bytes>Length-offset-24){counts.Truncated=1;break;}
        counts.Reports++;
        if((Data[offset+9]|Data[offset+10])&0xe0) {
            Data[offset+9]&=0x1f;Data[offset+10]&=0x1f;counts.PhyFixed++;
        }
        type=(uint16_t)(Data[offset]|((uint16_t)Data[offset+1]<<8));
        if((type&0x007f)==0x0018) {
            type|=0x0002;Data[offset]=(uint8_t)type;
            Data[offset+1]=(uint8_t)(type>>8);counts.ScanResponseFixed++;
        }
        offset+=24+(size_t)bytes;
    }
    return counts;
}
