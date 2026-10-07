/* SPDX-License-Identifier: MIT */
#include "CentauriFtab.h"
#define CEN_FTAB_LIMIT 0x4000000u
static ULONG FtabWord(const UCHAR *P)
{
    return (ULONG)P[0] | ((ULONG)P[1]<<8) | ((ULONG)P[2]<<16) | ((ULONG)P[3]<<24);
}
static NTSTATUS FtabDirectory(const UCHAR *Image, SIZE_T Bytes, BOOLEAN Sparse,
    ULONG *Count, ULONG *Required)
{
    ULONG count, directory, required;
    SIZE_T limit=Sparse?CEN_FTAB_LIMIT:Bytes;
    if (!Image || Bytes<0x30 || Bytes>CEN_FTAB_LIMIT ||
        RtlCompareMemory(Image+0x24,"ftab",4)!=4) return STATUS_INVALID_IMAGE_FORMAT;
    count=FtabWord(Image+0x28);
    if (!count || count>256) return STATUS_INVALID_IMAGE_FORMAT;
    directory=0x30+16*count;
    if (directory>Bytes || (Sparse && directory!=Bytes)) return STATUS_INVALID_IMAGE_FORMAT;
    required=directory;
    for (ULONG i=0;i<count;i++) {
        const UCHAR *entry=Image+0x30+16*i;
        ULONG offset=FtabWord(entry+4), length=FtabWord(entry+8);
        if (offset<directory || !length || offset>limit || length>limit-offset)
            return STATUS_INVALID_IMAGE_FORMAT;
        for (ULONG j=0;j<i;j++)
            if (RtlCompareMemory(entry,Image+0x30+16*j,4)==4)
                return STATUS_INVALID_IMAGE_FORMAT;
        if (offset+length>required) required=offset+length;
    }
    *Count=count;*Required=required;return STATUS_SUCCESS;
}
NTSTATUS CenFtabFind(const UCHAR *Image, SIZE_T ImageBytes,
    const CHAR Tag[4], ULONG *Offset, ULONG *Length)
{
    ULONG count,required;
    NTSTATUS status;
    if (!Tag || !Offset || !Length) return STATUS_INVALID_PARAMETER;
    status=FtabDirectory(Image,ImageBytes,FALSE,&count,&required);
    if (!NT_SUCCESS(status)) return status;
    for (ULONG i=0;i<count;i++) {
        const UCHAR *entry=Image+0x30+16*i;
        if (RtlCompareMemory(entry,Tag,4)==4) {
            *Offset=FtabWord(entry+4);*Length=FtabWord(entry+8);return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_FOUND;
}
NTSTATUS CenFtabSecondary(const UCHAR *Image, SIZE_T ImageBytes,
    ULONG *SeedOffset, ULONG *SeedBytes, ULONG *ArenaBytes)
{
    ULONG offset,length,count,required;
    NTSTATUS status;
    if (!SeedOffset || !SeedBytes || !ArenaBytes) return STATUS_INVALID_PARAMETER;
    status=CenFtabFind(Image,ImageBytes,"2ftb",&offset,&length);
    if (!NT_SUCCESS(status)) return status;
    status=FtabDirectory(Image+offset,length,TRUE,&count,&required);
    if (!NT_SUCCESS(status)) return status;
    *SeedOffset=offset;*SeedBytes=length;*ArenaBytes=required;
    return STATUS_SUCCESS;
}
