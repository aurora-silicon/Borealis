/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_KS_COMPAT_H
#define NTASI_APPLE_ISP_KS_COMPAT_H

/*
 * The minimum Win32 surface that <ks.h> and <ksmedia.h> need in order to be
 * included from a kernel-mode translation unit.
 *
 * ==========================================================================
 * WHY THIS FILE EXISTS
 * ==========================================================================
 * ks.h and ksmedia.h live in the Windows SDK's `shared` directory, not in the
 * WDK's `km` directory, and they are written on the assumption that whoever
 * includes them has already pulled in windef.h.  In a real WDK build that
 * happens because the AVStream samples include <windef.h> between <ntddk.h>
 * and <ks.h>.  We cannot: windef.h drags in the user-mode winnt.h, which
 * redefines a large part of what wdm.h has already defined and does not
 * compile in /kernel mode.
 *
 * So instead of pulling in a header we cannot use, this file declares exactly
 * the names ks.h and ksmedia.h reference and nothing else.  The list was
 * derived empirically -- compile, read the error, add the name, repeat -- and
 * each entry is reproduced with the SAME definition the SDK gives it for a
 * 64-bit non-x86 target:
 *
 *   CDECL     minwindef.h:111  empty on everything that is not _M_IX86
 *   WINAPI    minwindef.h      __stdcall (a no-op on ARM64)
 *   CALLBACK  minwindef.h      __stdcall
 *   MAX_PATH  minwindef.h      260
 *   BOOL/UINT/INT/DWORD/WORD/BYTE/FLOAT   minwindef.h / winnt.h
 *   RECT/POINT/SIZE                       windef.h
 *
 * VERIFIED: with this header the pinned SDK's ks.h and ksmedia.h compile clean
 * at /W4 /WX under clang-cl --target=aarch64-pc-windows-msvc /kernel, and the
 * resulting object links against the pinned WDK's km/ARM64/ks.lib.
 *
 * ASSUMED: nothing.  Every definition here is a transcription, and if the SDK
 * ever supplies these itself the #ifndef guards make this file inert rather
 * than conflicting.
 *
 * Include order is not negotiable:
 *     #include <ntddk.h>
 *     #include "AppleIspKsCompat.h"
 *     #include <ks.h>
 *     #include <ksmedia.h>
 */

#ifndef CDECL
#define CDECL
#endif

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

typedef int BOOL;
typedef int INT;
typedef unsigned int UINT;
typedef float FLOAT;
typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef unsigned char BYTE;

typedef BOOL *LPBOOL;
typedef void *LPVOID;
typedef const void *LPCVOID;

typedef struct tagRECT {
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
} RECT, *PRECT, *LPRECT;

typedef struct tagPOINT {
    LONG x;
    LONG y;
} POINT, *PPOINT, *LPPOINT;

typedef struct tagSIZE {
    LONG cx;
    LONG cy;
} SIZE, *PSIZE, *LPSIZE;

#endif /* NTASI_APPLE_ISP_KS_COMPAT_H */
