/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Read-only diagnostic surface of the AppleSmcGpio miniport, reachable
 * through GpioClx's IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION on the
 * controller device (CLIENT_ControllerSpecificFunction).
 *
 * This exists because only one ACPI device (\_SB.SMCG, ACPI\NTAS0052) is
 * published for the SMC hardware, so Stage-1 "prove reads before any
 * write" validation must be reachable through the miniport that owns it.
 * The surface is strictly read-only: READ_KEY, GET_KEY_INFO and GET_STATUS.
 * Pin writes remain exclusively CLIENT_WriteGpioPinsUsingMask driven by
 * GpioIo connection I/O; no diagnostic function can drive a pin.
 *
 * IT IS ALSO THE BATTERY DRIVER'S TRANSPORT.  AppleSmcBattery.sys lives on
 * its own devnode (\_SB.BAT0, ACPI\NTAS0053) and therefore cannot reach this
 * miniport through KMDF QueryInterface, which travels down a stack and not
 * across.  It opens GUID_DEVINTERFACE_APPLE_SMC -- exposed by whichever
 * driver owns the mailbox -- and sends the functions below.  That is
 * deliberate: the SMC ASC block has exactly one owner, and a second RTKit
 * client on the same mailbox would corrupt both.
 */

#define APPLE_SMCGPIO_DIAG_VERSION 2u

#define APPLE_SMCGPIO_DIAG_GET_STATUS 1u
#define APPLE_SMCGPIO_DIAG_READ_KEY 2u
/*
 * Added at version 2 for the battery miniport.  Its decoder refuses any
 * payload whose width is not the one that key has always had, so the caller
 * must learn the width from the firmware rather than invent it: a key whose
 * size changed is a key whose meaning we no longer know.
 */
#define APPLE_SMCGPIO_DIAG_GET_KEY_INFO 3u

typedef struct _APPLE_SMCGPIO_DIAG_IN {
    UINT32 Version;  /* APPLE_SMCGPIO_DIAG_VERSION */
    UINT32 Function; /* APPLE_SMCGPIO_DIAG_* */
    UCHAR Key[4];    /* READ_KEY and GET_KEY_INFO only */
    UINT32 Size;     /* READ_KEY only, 1..32 */
} APPLE_SMCGPIO_DIAG_IN, *PAPPLE_SMCGPIO_DIAG_IN;

#define APPLE_SMCGPIO_DIAG_MAX_READ 32u

typedef struct _APPLE_SMCGPIO_DIAG_OUT {
    UINT32 SessionUp;
    UINT32 Crashed;
    UINT64 ShmemAddress;
    UINT32 NotificationCount;
    UINT32 LastResultCode;
    UINT64 ConnectedMask;
    UINT32 Size;                              /* READ_KEY only */
    UCHAR Data[APPLE_SMCGPIO_DIAG_MAX_READ];  /* READ_KEY only */
    /* GET_KEY_INFO only: the firmware's own width and type for the key. */
    UINT32 KeySize;
    UCHAR KeyTypeCode[4];                     /* four ASCII, e.g. "ui16" */
    UINT32 KeyFlags;
} APPLE_SMCGPIO_DIAG_OUT, *PAPPLE_SMCGPIO_DIAG_OUT;
