/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Read-only diagnostic control surface for the Apple SMC driver.
 *
 * This interface exists so key *reads* can be proven stable on hardware
 * before any write path is exercised (drivers/AppleSmcGpio/README.md,
 * Stage 1: "No writes until reads are proven"). It deliberately exposes no
 * write operation of any kind: READ_KEY, GET_KEY_INFO and GET_KEY_BY_INDEX
 * are the only SMC commands reachable from user mode. Benign starter keys:
 * "#KEY" (key count, ui32) and the battery/charge telemetry family.
 */

/* {7f3ea6f2-96a4-4c0f-b6a8-2a8a55e0be26} */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_SMC,
    0x7f3ea6f2, 0x96a4, 0x4c0f,
    0xb6, 0xa8, 0x2a, 0x8a, 0x55, 0xe0, 0xbe, 0x26);

#define APPLE_SMC_DEVICE_TYPE 0x8a32u

#define IOCTL_APPLE_SMC_GET_STATUS \
    CTL_CODE(APPLE_SMC_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_SMC_READ_KEY \
    CTL_CODE(APPLE_SMC_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_SMC_GET_KEY_INFO \
    CTL_CODE(APPLE_SMC_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_SMC_GET_KEY_BY_INDEX \
    CTL_CODE(APPLE_SMC_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

#define APPLE_SMC_MAX_READ 255u

typedef struct _APPLE_SMC_STATUS_OUT {
    /* Nonzero when the RTKit session is booted with validated shared
     * memory and has not crashed. */
    UINT32 SessionUp;
    UINT32 Crashed;
    /* Shared-memory address the SMC returned after SMC_INITIALIZE
     * (validated to lie inside the SRAM aperture). */
    UINT64 ShmemAddress;
    UINT32 NotificationCount;
    UINT32 LastNotification;
    /* Result code of the most recent failed SMC command (0 if none). */
    UINT32 LastResultCode;
} APPLE_SMC_STATUS_OUT, *PAPPLE_SMC_STATUS_OUT;

typedef struct _APPLE_SMC_READ_KEY_IN {
    /* Four ASCII characters, e.g. { '#', 'K', 'E', 'Y' }. */
    UCHAR Key[4];
    /* 1..APPLE_SMC_MAX_READ bytes. */
    UINT32 Size;
} APPLE_SMC_READ_KEY_IN, *PAPPLE_SMC_READ_KEY_IN;

typedef struct _APPLE_SMC_READ_KEY_OUT {
    UINT32 Size;
    UCHAR Data[APPLE_SMC_MAX_READ];
} APPLE_SMC_READ_KEY_OUT, *PAPPLE_SMC_READ_KEY_OUT;

typedef struct _APPLE_SMC_KEY_INFO_IN {
    UCHAR Key[4];
} APPLE_SMC_KEY_INFO_IN, *PAPPLE_SMC_KEY_INFO_IN;

typedef struct _APPLE_SMC_KEY_INFO_OUT {
    UINT32 Size;
    /* Four ASCII characters, e.g. "ui32". */
    UCHAR TypeCode[4];
    UINT32 Flags;
} APPLE_SMC_KEY_INFO_OUT, *PAPPLE_SMC_KEY_INFO_OUT;

typedef struct _APPLE_SMC_KEY_BY_INDEX_IN {
    UINT32 Index;
} APPLE_SMC_KEY_BY_INDEX_IN, *PAPPLE_SMC_KEY_BY_INDEX_IN;

typedef struct _APPLE_SMC_KEY_BY_INDEX_OUT {
    UCHAR Key[4];
} APPLE_SMC_KEY_BY_INDEX_OUT, *PAPPLE_SMC_KEY_BY_INDEX_OUT;
