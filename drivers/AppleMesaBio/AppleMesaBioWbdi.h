/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioWbdi.h — the WBDI surface, usable from kernel mode.
 *
 * The SDK's <winbio_ioctl.h> pulls in <winbio_types.h>, which is a user-mode
 * header: it needs DWORD, RECT, POINT and SECURITY_MAX_SID_SIZE from windef.h /
 * winnt.h and will not compile against ntddk.h. That is not an oversight in the
 * SDK — every WBDI sample Microsoft ships is UMDF, so the question never comes
 * up. This driver is KMDF because its lower edge is SEP mailbox MMIO and a
 * dart-sep mapping, neither reachable from user mode, so it needs its own copy
 * of the small part of that contract a driver actually touches.
 *
 * Every definition here is transcribed from
 *   Include/10.0.26100.0/shared/winbio_ioctl.h
 *   Include/10.0.26100.0/shared/winbio_types.h
 * and is checked against the originals at compile time in
 * adapters/AppleMesaBioAdapter.h, which is user mode and can legally include
 * both. A transcription error therefore fails the adapter build rather than
 * silently mis-parsing an IOCTL at runtime — which is the only reason a
 * hand-copied ABI is acceptable here.
 */
#ifndef APPLE_MESA_BIO_WBDI_H
#define APPLE_MESA_BIO_WBDI_H

#include <ntddk.h>

/*
 * HRESULT values. ntddk.h declares the HRESULT type but not the COM success
 * codes — those live in winerror.h, which is user mode. WBDI payloads carry an
 * HRESULT in WinBioHresult, so the driver needs at least the ones it returns.
 */
#ifndef S_OK
#define S_OK    ((HRESULT)0L)
#endif
#ifndef S_FALSE
#define S_FALSE ((HRESULT)1L)
#endif

/* ---- scalars (winbio_types.h) ---- */
typedef ULONG  WINBIO_BIOMETRIC_TYPE;
typedef ULONG  WINBIO_BIOMETRIC_SENSOR_SUBTYPE;
typedef ULONG  WINBIO_CAPABILITIES;
typedef ULONG  WINBIO_SENSOR_STATUS,  *PWINBIO_SENSOR_STATUS;
typedef ULONG  WINBIO_SENSOR_MODE;
typedef ULONG  WINBIO_REJECT_DETAIL,  *PWINBIO_REJECT_DETAIL;
typedef ULONG  WINBIO_INDICATOR_STATUS, *PWINBIO_INDICATOR_STATUS;
typedef UCHAR  WINBIO_BIOMETRIC_SUBTYPE;
typedef UCHAR  WINBIO_BIR_PURPOSE;
typedef UCHAR  WINBIO_BIR_DATA_FLAGS;
typedef ULONG  WINBIO_WAKE_REASON,     *PWINBIO_WAKE_REASON;
typedef GUID   WINBIO_UUID;

#define WINBIO_MAX_STRING_LEN 256
typedef WCHAR WINBIO_STRING[WINBIO_MAX_STRING_LEN];

typedef struct _WINBIO_VERSION {
    ULONG MajorVersion;
    ULONG MinorVersion;
} WINBIO_VERSION, *PWINBIO_VERSION;

typedef struct _WINBIO_REGISTERED_FORMAT {
    USHORT Owner;
    USHORT Type;
} WINBIO_REGISTERED_FORMAT, *PWINBIO_REGISTERED_FORMAT;

/* ---- constants ---- */
#define WINBIO_TYPE_FINGERPRINT             ((WINBIO_BIOMETRIC_TYPE)0x00000008)
#define WINBIO_FP_SENSOR_SUBTYPE_TOUCH      ((WINBIO_BIOMETRIC_SENSOR_SUBTYPE)0x00000002)

#define WINBIO_CAPABILITY_SENSOR            ((WINBIO_CAPABILITIES)0x00000001)
#define WINBIO_CAPABILITY_MATCHING          ((WINBIO_CAPABILITIES)0x00000002)
#define WINBIO_CAPABILITY_DATABASE          ((WINBIO_CAPABILITIES)0x00000004)
#define WINBIO_CAPABILITY_PROCESSING        ((WINBIO_CAPABILITIES)0x00000008)
#define WINBIO_CAPABILITY_ENCRYPTION        ((WINBIO_CAPABILITIES)0x00000010)
#define WINBIO_CAPABILITY_NAVIGATION        ((WINBIO_CAPABILITIES)0x00000020)
#define WINBIO_CAPABILITY_INDICATOR         ((WINBIO_CAPABILITIES)0x00000040)
#define WINBIO_CAPABILITY_VIRTUAL_SENSOR    ((WINBIO_CAPABILITIES)0x00000080)
#define WINBIO_CAPABILITY_SECURE_SENSOR     ((WINBIO_CAPABILITIES)0x00000100)
#define WINBIO_CAPABILITY_SCP_V1            ((WINBIO_CAPABILITIES)0x00000200)
/*
 * The sensor can wake the machine, or at least report a touch that arrived
 * without anyone having asked for a capture. This is the capability behind
 * IOCTL_BIOMETRIC_NOTIFY_WAKE and the V6 StartNotifyWake/FinishNotifyWake pair,
 * and it is what makes "finger is on the sensor" reachable at all: every other
 * WBDI path is a reply to a capture the framework requested.
 */
#define WINBIO_CAPABILITY_WAKE              ((WINBIO_CAPABILITIES)0x00000400)

#define WINBIO_SENSOR_STATUS_UNKNOWN        ((WINBIO_SENSOR_STATUS)0)
#define WINBIO_SENSOR_ACCEPT                ((WINBIO_SENSOR_STATUS)1)
#define WINBIO_SENSOR_REJECT                ((WINBIO_SENSOR_STATUS)2)
#define WINBIO_SENSOR_READY                 ((WINBIO_SENSOR_STATUS)3)
#define WINBIO_SENSOR_BUSY                  ((WINBIO_SENSOR_STATUS)4)
#define WINBIO_SENSOR_NOT_CALIBRATED        ((WINBIO_SENSOR_STATUS)5)
#define WINBIO_SENSOR_FAILURE               ((WINBIO_SENSOR_STATUS)6)

#define WINBIO_INDICATOR_ON                 ((WINBIO_INDICATOR_STATUS)1)
#define WINBIO_INDICATOR_OFF                ((WINBIO_INDICATOR_STATUS)2)

#define WINBIO_PURPOSE_VERIFY                    ((WINBIO_BIR_PURPOSE)0x01)
#define WINBIO_PURPOSE_IDENTIFY                  ((WINBIO_BIR_PURPOSE)0x02)
#define WINBIO_PURPOSE_ENROLL                    ((WINBIO_BIR_PURPOSE)0x04)
#define WINBIO_PURPOSE_ENROLL_FOR_VERIFICATION   ((WINBIO_BIR_PURPOSE)0x08)
#define WINBIO_PURPOSE_ENROLL_FOR_IDENTIFICATION ((WINBIO_BIR_PURPOSE)0x10)

#define WINBIO_DATA_FLAG_PROCESSED          ((WINBIO_BIR_DATA_FLAGS)0x80)

/*
 * Fingerprint reject details. Note the spelling: these are WINBIO_FP_*, not the
 * WINBIO_ANSI_381_FP_* that the ANSI position constants might lead you to
 * expect. AppleMesaBioCore.h keeps numerically identical copies so the portable
 * core need not include any of this.
 */
#define WINBIO_FP_TOO_HIGH                  ((WINBIO_REJECT_DETAIL)1)
#define WINBIO_FP_TOO_LOW                   ((WINBIO_REJECT_DETAIL)2)
#define WINBIO_FP_TOO_LEFT                  ((WINBIO_REJECT_DETAIL)3)
#define WINBIO_FP_TOO_RIGHT                 ((WINBIO_REJECT_DETAIL)4)
#define WINBIO_FP_TOO_FAST                  ((WINBIO_REJECT_DETAIL)5)
#define WINBIO_FP_TOO_SLOW                  ((WINBIO_REJECT_DETAIL)6)
#define WINBIO_FP_POOR_QUALITY              ((WINBIO_REJECT_DETAIL)7)
#define WINBIO_FP_TOO_SKEWED                ((WINBIO_REJECT_DETAIL)8)
#define WINBIO_FP_TOO_SHORT                 ((WINBIO_REJECT_DETAIL)9)
#define WINBIO_FP_MERGE_FAILURE             ((WINBIO_REJECT_DETAIL)10)

#define WINBIO_WAKE_REASON_UNKNOWN          ((WINBIO_WAKE_REASON)0)
#define WINBIO_WAKE_REASON_TOUCH            ((WINBIO_WAKE_REASON)1)

#define WINBIO_WBDI_MAJOR_VERSION 0x1
#define WINBIO_WBDI_MINOR_VERSION 0x0

/* ---- payloads (winbio_ioctl.h) ---- */
typedef struct _WINBIO_DATA {
    ULONG Size;
    UCHAR Data[1];
} WINBIO_DATA, *PWINBIO_DATA;

typedef struct _WINBIO_SENSOR_ATTRIBUTES {
    ULONG                           PayloadSize;
    HRESULT                         WinBioHresult;
    WINBIO_VERSION                  WinBioVersion;
    WINBIO_BIOMETRIC_TYPE           SensorType;
    WINBIO_BIOMETRIC_SENSOR_SUBTYPE SensorSubType;
    WINBIO_CAPABILITIES             Capabilities;
    WINBIO_STRING                   ManufacturerName;
    WINBIO_STRING                   ModelName;
    WINBIO_STRING                   SerialNumber;
    WINBIO_VERSION                  FirmwareVersion;
    ULONG                           SupportedFormatEntries;
    WINBIO_REGISTERED_FORMAT        SupportedFormat[1];
} WINBIO_SENSOR_ATTRIBUTES, *PWINBIO_SENSOR_ATTRIBUTES;

typedef struct _WINBIO_DIAGNOSTICS {
    ULONG                PayloadSize;
    HRESULT              WinBioHresult;
    WINBIO_SENSOR_STATUS SensorStatus;
    WINBIO_DATA          VendorDiagnostics;
} WINBIO_DIAGNOSTICS, *PWINBIO_DIAGNOSTICS;

typedef struct _WINBIO_CAPTURE_PARAMETERS {
    ULONG                    PayloadSize;
    WINBIO_BIR_PURPOSE       Purpose;
    WINBIO_REGISTERED_FORMAT Format;
    WINBIO_UUID              VendorFormat;
    WINBIO_BIR_DATA_FLAGS    Flags;
} WINBIO_CAPTURE_PARAMETERS, *PWINBIO_CAPTURE_PARAMETERS;

/*
 * IOCTL_BIOMETRIC_NOTIFY_WAKE's reply. The request is issued asynchronously and
 * sits pended in the driver until a finger arrives — it is the only WBDI path
 * where the device speaks first.
 */
typedef struct _WINBIO_NOTIFY_WAKE {
    ULONG              PayloadSize;
    HRESULT            WinBioHresult;
    WINBIO_WAKE_REASON Reason;
} WINBIO_NOTIFY_WAKE, *PWINBIO_NOTIFY_WAKE;

typedef struct _WINBIO_CAPTURE_DATA {
    ULONG                PayloadSize;
    HRESULT              WinBioHresult;
    WINBIO_SENSOR_STATUS SensorStatus;
    WINBIO_REJECT_DETAIL RejectDetail;
    WINBIO_DATA          CaptureData;
} WINBIO_CAPTURE_DATA, *PWINBIO_CAPTURE_DATA;

/* ---- control codes ---- */
#ifndef FILE_DEVICE_BIOMETRIC
#define FILE_DEVICE_BIOMETRIC 0x00000044
#endif

#define BIO_CTL_CODE(code) \
    CTL_CODE(FILE_DEVICE_BIOMETRIC, (code), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_BIOMETRIC_GET_ATTRIBUTES      BIO_CTL_CODE(0x001)
#define IOCTL_BIOMETRIC_RESET               BIO_CTL_CODE(0x002)
#define IOCTL_BIOMETRIC_CALIBRATE           BIO_CTL_CODE(0x003)
#define IOCTL_BIOMETRIC_GET_SENSOR_STATUS   BIO_CTL_CODE(0x004)
#define IOCTL_BIOMETRIC_CAPTURE_DATA        BIO_CTL_CODE(0x005)
#define IOCTL_BIOMETRIC_UPDATE_FIRMWARE     BIO_CTL_CODE(0x006)
#define IOCTL_BIOMETRIC_GET_SUPPORTED_ALGORITHMS BIO_CTL_CODE(0x007)
#define IOCTL_BIOMETRIC_GET_INDICATOR       BIO_CTL_CODE(0x008)
#define IOCTL_BIOMETRIC_SET_INDICATOR       BIO_CTL_CODE(0x009)
#define IOCTL_BIOMETRIC_GET_PRIVATE_SENSOR_TYPE BIO_CTL_CODE(0x00A)
#define IOCTL_BIOMETRIC_NOTIFY_WAKE         BIO_CTL_CODE(0x00D)

/*
 * The biometric reader device interface. Declared here rather than taken from
 * the SDK for the same reason as everything else in this file; the adapter build
 * asserts the bytes match.
 *   {E2B5183A-99EA-4cc3-AD6B-80CA8D715B80}
 */
DEFINE_GUID(GUID_DEVINTERFACE_BIOMETRIC_READER,
            0xe2b5183a, 0x99ea, 0x4cc3,
            0xad, 0x6b, 0x80, 0xca, 0x8d, 0x71, 0x5b, 0x80);

#endif /* APPLE_MESA_BIO_WBDI_H */
