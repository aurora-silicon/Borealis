/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_KS_COMPAT_H
#define NTASI_APPLE_MCA_KS_COMPAT_H

/*
 * Everything that has to exist before <ks.h> can be included in a kernel
 * translation unit.
 *
 * Shared by AppleMcaAcx.c and AppleMcaAcxRender.c.  It was duplicated between
 * them for one build; two copies of a list of Win32 spellings that <ks.h>
 * happens to need is exactly the kind of thing that drifts, and the drift
 * shows up as a wall of typedef-redefinition errors pointing at Microsoft's
 * headers rather than at the copy that fell behind.  AppleIsp has the same
 * file for the same reason (AppleIspKsCompat.h).
 *
 * Include this, then <ks.h>, then <mmreg.h>, then <ksmedia.h>, in that order.
 * mmreg.h must precede ksmedia.h: ksmedia.h guards
 * KSDATAFORMAT_WAVEFORMATEXTENSIBLE behind `#if defined(_INC_MMSYSTEM) ||
 * defined(_INC_MMREG)`, so without it the struct silently does not exist and
 * the error points at an unrelated ACX typedef.
 */

/*
 * ks.h's DEFINE_GUIDSTRUCT expands through wdm.h's DEFINE_GUIDEX, which spells
 * the storage class `EXTERN_C const CDECL GUID name`.  CDECL is a windef.h
 * artefact of the x86 calling conventions and is defined nowhere in the ARM64
 * kernel headers, so every GUID declaration in ks.h fails to parse.  On ARM64
 * there is exactly one calling convention, so the correct expansion is empty.
 */
#ifndef CDECL
#define CDECL
#endif

/*
 * The pinned WDK ships no Include/km/ks.h, so the SDK's Include/shared copy is
 * what gets used, and that copy leans on Win32 spellings the kernel headers
 * never define.  They are supplied here rather than by pulling in windef.h,
 * which would drag the whole user-mode type system into a kernel translation
 * unit.  Identical to the shims AppleAopAudio needed; both are load-bearing.
 */
#ifndef BOOL
typedef int BOOL;
#endif
#ifndef FLOAT
typedef float FLOAT;
#endif
typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef unsigned char BYTE;
#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef CALLBACK
#define CALLBACK __stdcall
#endif
#ifndef APIENTRY
#define APIENTRY WINAPI
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
typedef struct tagRECT { LONG left; LONG top; LONG right; LONG bottom; } RECT;
typedef struct tagSIZE { LONG cx; LONG cy; } SIZE;
typedef struct tagPOINT { LONG x; LONG y; } POINT;
typedef DWORD COLORREF;
typedef unsigned int UINT;
typedef int INT;
#ifndef NEAR
#define NEAR
#endif
#ifndef FAR
#define FAR
#endif
typedef struct tagBITMAPINFOHEADER {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
} BITMAPINFOHEADER;

#endif /* NTASI_APPLE_MCA_KS_COMPAT_H */
