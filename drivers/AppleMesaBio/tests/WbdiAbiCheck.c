/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * WbdiAbiCheck.c — prove AppleMesaBioWbdi.h matches the Windows SDK.
 *
 * The driver is KMDF, so it cannot include <winbio_ioctl.h>: that header pulls
 * in <winbio_types.h>, which needs windef.h/winnt.h and will not compile
 * against ntddk.h. AppleMesaBioWbdi.h is therefore a hand transcription of the
 * part of the WBDI ABI the driver touches, and a hand transcription is only
 * acceptable if something checks it.
 *
 * adapters/AppleMesaBioAdapter.h does that check in the normal build, being the
 * one translation unit that legitimately sees both. This file is the same check
 * without the adapter's dependencies: it needs no MSVC CRT and no windows.h, so
 * it runs on the build host as part of tests/run-host-tests.sh. That matters
 * because the vendored toolchain here has the WDK and the SDK headers but no
 * user-mode CRT, so the adapter cannot be compiled on this machine at all — and
 * "the ABI is unverified until someone finds a Windows box" is not a state this
 * driver should sit in.
 *
 * The prelude below supplies only the primitives winbio_types.h needs. It is not
 * a windows.h substitute and is not used by anything that ships.
 */

/* ---- minimal user-mode primitives ---- */
typedef unsigned long       DWORD;
typedef unsigned short      WORD;
typedef unsigned char       BYTE;
typedef unsigned long       ULONG;
typedef unsigned short      USHORT;
typedef unsigned char       UCHAR;
typedef long                LONG;
typedef unsigned short      WCHAR;
typedef void               *HANDLE;
typedef long                HRESULT;
typedef int                 BOOL;
typedef unsigned char       BOOLEAN;
typedef unsigned long long  ULONG64;
typedef unsigned long long  ULONGLONG;
typedef long long           LONGLONG;
typedef unsigned int        ULONG32;
typedef int                 LONG32;
typedef char                CHAR;
typedef unsigned int        UINT32;
typedef unsigned short      UINT16;
typedef unsigned long long  SIZE_T;
typedef union _LARGE_INTEGER { struct { DWORD LowPart; LONG HighPart; }; LONGLONG QuadPart; } LARGE_INTEGER;

typedef struct _GUID {
    unsigned long  Data1;
    unsigned short Data2;
    unsigned short Data3;
    unsigned char  Data4[8];
} GUID;

typedef struct tagRECT  { LONG left, top, right, bottom; } RECT;
typedef struct tagPOINT { LONG x, y; } POINT;

#define SECURITY_MAX_SID_SIZE 68
#define ANYSIZE_ARRAY 1
#define FAR
#define WINAPI
#define DECLSPEC_ALIGN(x)
#define WINBIO_API

/* winbio_ioctl.h declares the device-interface GUID with this. */
#define DEFINE_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
    static const GUID name = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }

#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#define METHOD_BUFFERED   0
#define FILE_ANY_ACCESS   0
#define FILE_WRITE_ACCESS 2
#endif

#include <winbio_types.h>
#include <winbio_ioctl.h>
/* The adapter header is user mode and needs a real windows.h, so only the
 * version constants are pulled in here — enough to pin what the sensor table
 * declares itself as. */
#define WINBIO_SENSOR_INTERFACE_VERSION_6 \
    ((WINBIO_ADAPTER_INTERFACE_VERSION){ (USHORT)6, (USHORT)0 })
typedef struct _WINBIO_ADAPTER_INTERFACE_VERSION {
    USHORT MajorVersion;
    USHORT MinorVersion;
} WINBIO_ADAPTER_INTERFACE_VERSION;

/* Our numbers, as the driver and the adapters both see them. */
#include "../AppleMesaBioProtocol.h"

/*
 * A failed CHECK is a negative array size, i.e. a compile error naming the line.
 * Two levels so __LINE__ expands before pasting; without that every typedef gets
 * the same name and only the first one is really checked.
 *
 * The GUID checks below compare fields of a `static const GUID` — not a constant
 * expression in C, so clang folds the array bound and warns
 * (-Wgnu-folding-constant). It still rejects a mismatch, which is the point;
 * run-host-tests.sh silences just that warning.
 */
#define CHECK_(expr, line) typedef char wbdi_abi_check_##line[(expr) ? 1 : -1]
#define CHECK__(expr, line) CHECK_(expr, line)
#define CHECK(expr) CHECK__(expr, __LINE__)

/* ---- payload geometry (the literals in AppleMesaBioProtocol.h) ---- */
CHECK(sizeof(WINBIO_SENSOR_ATTRIBUTES)  == MESA_WBDI_SIZEOF_SENSOR_ATTRIBUTES);
CHECK(sizeof(WINBIO_CAPTURE_DATA)       == MESA_WBDI_SIZEOF_CAPTURE_DATA);
CHECK(sizeof(WINBIO_CAPTURE_PARAMETERS) == MESA_WBDI_SIZEOF_CAPTURE_PARAMETERS);
CHECK(sizeof(WINBIO_DIAGNOSTICS)        == MESA_WBDI_SIZEOF_DIAGNOSTICS);
CHECK(__builtin_offsetof(WINBIO_CAPTURE_DATA, CaptureData.Data) ==
      MESA_WBDI_OFFSET_CAPTURE_DATA_BYTES);

/* ---- the vendor channel ---- */
CHECK(IOCTL_MESA_BIO_VENDOR == IOCTL_BIOMETRIC_VENDOR);
CHECK(IOCTL_MESA_BIO_VENDOR_PRIVILEGED != IOCTL_BIOMETRIC_VENDOR);

/* ---- reject details: WINBIO_FP_*, not WINBIO_ANSI_381_FP_* ---- */
CHECK(MESA_BIO_REJECT_TOO_HIGH     == WINBIO_FP_TOO_HIGH);
CHECK(MESA_BIO_REJECT_TOO_LOW      == WINBIO_FP_TOO_LOW);
CHECK(MESA_BIO_REJECT_TOO_LEFT     == WINBIO_FP_TOO_LEFT);
CHECK(MESA_BIO_REJECT_TOO_RIGHT    == WINBIO_FP_TOO_RIGHT);
CHECK(MESA_BIO_REJECT_TOO_FAST     == WINBIO_FP_TOO_FAST);
CHECK(MESA_BIO_REJECT_TOO_SLOW     == WINBIO_FP_TOO_SLOW);
CHECK(MESA_BIO_REJECT_POOR_QUALITY == WINBIO_FP_POOR_QUALITY);
CHECK(MESA_BIO_REJECT_TOO_SKEWED   == WINBIO_FP_TOO_SKEWED);
CHECK(MESA_BIO_REJECT_TOO_SHORT    == WINBIO_FP_TOO_SHORT);
CHECK(MESA_BIO_REJECT_MERGE_FAIL   == WINBIO_FP_MERGE_FAILURE);

/* ---- the SID buffer the index sizes itself from ---- */
CHECK(MESA_BIO_MAX_SID_BYTES == SECURITY_MAX_SID_SIZE);

/* ---- constants the driver reports in GET_ATTRIBUTES ---- */
CHECK(WINBIO_TYPE_FINGERPRINT        == 0x00000008);
CHECK(WINBIO_FP_SENSOR_SUBTYPE_TOUCH == 0x00000002);
CHECK(WINBIO_CAPABILITY_SENSOR       == 0x00000001);
CHECK(WINBIO_CAPABILITY_MATCHING     == 0x00000002);
CHECK(WINBIO_CAPABILITY_DATABASE     == 0x00000004);
CHECK(WINBIO_CAPABILITY_PROCESSING   == 0x00000008);
CHECK(WINBIO_SENSOR_ACCEPT           == 1);
CHECK(WINBIO_SENSOR_READY            == 3);
CHECK(WINBIO_SENSOR_BUSY             == 4);
CHECK(WINBIO_SENSOR_NOT_CALIBRATED   == 5);
CHECK(WINBIO_SENSOR_FAILURE          == 6);
CHECK(WINBIO_INDICATOR_ON            == 1);
CHECK(WINBIO_INDICATOR_OFF           == 2);
CHECK(WINBIO_PURPOSE_VERIFY                    == 0x01);
CHECK(WINBIO_PURPOSE_IDENTIFY                  == 0x02);
CHECK(WINBIO_PURPOSE_ENROLL                    == 0x04);
CHECK(WINBIO_PURPOSE_ENROLL_FOR_VERIFICATION   == 0x08);
CHECK(WINBIO_PURPOSE_ENROLL_FOR_IDENTIFICATION == 0x10);
CHECK(WINBIO_DATA_FLAG_PROCESSED               == 0x80);
CHECK(WINBIO_SENSOR_ADVANCED_MODE              == 2);

/* ---- wake on touch (the finger-detect path) ---- */
CHECK(sizeof(WINBIO_NOTIFY_WAKE)     == MESA_WBDI_SIZEOF_NOTIFY_WAKE);
CHECK(WINBIO_WAKE_REASON_UNKNOWN     == 0);
CHECK(WINBIO_WAKE_REASON_TOUCH       == 1);
CHECK(WINBIO_CAPABILITY_WAKE         == 0x00000400);
CHECK(WINBIO_SENSOR_STATUS_UNKNOWN   == 0);
CHECK(WINBIO_SENSOR_REJECT           == 2);
CHECK(WINBIO_SUBTYPE_ANY             == 0xFF);

/* ---- the adapter interface version the sensor declares ---- */
CHECK(WINBIO_SENSOR_INTERFACE_VERSION_6.MajorVersion == 6);

/* ---- control codes ---- */
CHECK(IOCTL_BIOMETRIC_GET_ATTRIBUTES    == CTL_CODE(0x44, 0x001, 0, 0));
CHECK(IOCTL_BIOMETRIC_RESET             == CTL_CODE(0x44, 0x002, 0, 0));
CHECK(IOCTL_BIOMETRIC_CALIBRATE         == CTL_CODE(0x44, 0x003, 0, 0));
CHECK(IOCTL_BIOMETRIC_GET_SENSOR_STATUS == CTL_CODE(0x44, 0x004, 0, 0));
CHECK(IOCTL_BIOMETRIC_CAPTURE_DATA      == CTL_CODE(0x44, 0x005, 0, 0));
CHECK(IOCTL_BIOMETRIC_UPDATE_FIRMWARE   == CTL_CODE(0x44, 0x006, 0, 0));
CHECK(IOCTL_BIOMETRIC_GET_INDICATOR     == CTL_CODE(0x44, 0x008, 0, 0));
CHECK(IOCTL_BIOMETRIC_SET_INDICATOR     == CTL_CODE(0x44, 0x009, 0, 0));
CHECK(IOCTL_BIOMETRIC_GET_SUPPORTED_ALGORITHMS == CTL_CODE(0x44, 0x007, 0, 0));
CHECK(IOCTL_BIOMETRIC_GET_PRIVATE_SENSOR_TYPE  == CTL_CODE(0x44, 0x00A, 0, 0));
CHECK(IOCTL_BIOMETRIC_NOTIFY_WAKE       == CTL_CODE(0x44, 0x00D, 0, 0));

/*
 * The device-interface GUID the driver registers, field by field at compile
 * time. A wrong interface GUID produces a device that starts cleanly and that
 * WbioSrvc never finds — a genuinely confusing failure, and one no runtime test
 * on this host could catch, since nothing here can execute an ARM64 Windows
 * binary.
 */
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data1 == 0xe2b5183aUL);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data2 == 0x99ea);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data3 == 0x4cc3);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[0] == 0xad);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[1] == 0x6b);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[2] == 0x80);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[3] == 0xca);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[4] == 0x8d);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[5] == 0x71);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[6] == 0x5b);
CHECK(GUID_DEVINTERFACE_BIOMETRIC_READER.Data4[7] == 0x80);

int main(void)
{
    return 0;
}
