/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * User-mode ABI for the hv_xfer bulk channel hosted inside AppleSerial.sys.
 *
 * WHY THIS LIVES IN THE SERIAL DRIVER.  The channel needs two things user mode
 * cannot do: a mapping of an MMIO doorbell, and a physically contiguous cached
 * buffer whose physical address it can hand to EL2.  \Device\PhysicalMemory
 * has been closed to user mode since Server 2003 SP1, so a kernel component is
 * unavoidable.  A NEW devnode costs a boot to validate on this project; the
 * AppleSerial function driver already binds ACPI\APPL8900, already starts, and
 * is already proven on this hardware, so the channel rides in it and costs a
 * driver update and a devnode restart instead.  Nothing here touches the UART.
 *
 * HOW TO OPEN IT.  AppleSerial publishes a second symbolic link beside its
 * \DosDevices\COM1 one, so the client does not have to know the COM number and
 * does not have to enumerate a device interface:
 *
 *     CreateFile("\\\\.\\AppleHvXfer", GENERIC_READ | GENERIC_WRITE,
 *                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
 *                OPEN_EXISTING, 0, NULL)
 *
 * \\.\COM1 works identically -- it is the same device object.  The device is
 * not exclusive, so opening it does not disturb whatever already holds the
 * console.  Access control is the Ports class default (SYSTEM and
 * Administrators); every control code below carries FILE_WRITE_ACCESS except
 * INFO, so a read-only handle cannot ring the doorbell.
 *
 * THE ONE THING A CLIENT MUST GET RIGHT.  ATTACH is the only operation that
 * touches the doorbell for the first time, and the doorbell only exists on a
 * boot where the operator ran m1n1 with the channel enabled.  On any other
 * boot that physical address is not mapped into the guest at all, and reading
 * it takes a stage-2 abort that parks the vCPU in the hypervisor shell.  There
 * is no way for the guest to find that out safely first.  So the doorbell base
 * is never read from the registry and never persisted: it must be passed in
 * explicitly, by an operator who knows m1n1 printed it this boot.  Everything
 * else in this driver is inert until then.
 */

#ifndef CTL_CODE
/* Lets a host test or an offline decoder compile this header with no WDK. */
#define CTL_CODE(DeviceType, Function, Method, Access)                        \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#define METHOD_BUFFERED 0
#define FILE_READ_ACCESS 1
#define FILE_WRITE_ACCESS 2
#define FILE_DEVICE_UNKNOWN 0x00000022
#endif

/*
 * FILE_DEVICE_UNKNOWN rather than FILE_DEVICE_SERIAL_PORT, deliberately: it
 * makes collision with the IOCTL_SERIAL_* space that shares this queue
 * structurally impossible rather than merely unlikely.  Function codes are in
 * the 0x800+ vendor range, matching AppleSmcIoctl.h / AppleAopIoctl.h.
 */
#define APPLE_HVXFER_DEVICE_TYPE FILE_DEVICE_UNKNOWN

#define IOCTL_APPLE_HVXFER_ATTACH                                             \
    CTL_CODE(APPLE_HVXFER_DEVICE_TYPE, 0x880, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_APPLE_HVXFER_DETACH                                             \
    CTL_CODE(APPLE_HVXFER_DEVICE_TYPE, 0x881, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_APPLE_HVXFER_INFO                                               \
    CTL_CODE(APPLE_HVXFER_DEVICE_TYPE, 0x882, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_HVXFER_COMMAND                                            \
    CTL_CODE(APPLE_HVXFER_DEVICE_TYPE, 0x883, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/* Bumped whenever a struct below changes shape.  Every handler validates it
 * and fails STATUS_REVISION_MISMATCH, so a stale client cannot be silently
 * misread -- the AppleSmcGpioIoctl.h convention. */
#define APPLE_HVXFER_ABI_VERSION 1u

#define APPLE_HVXFER_IOCTL_NAME_SIZE 64u

/* -- ATTACH -------------------------------------------------------------- */

/*
 * Map the window with MmMapIoSpaceEx instead of handing EL2 a guest-owned
 * buffer.  NOT the default and not recommended; see the coherency discussion
 * in AppleSerial/README.md.  m1n1's window is DRAM that is deliberately absent
 * from the guest's firmware memory map, so Windows has no PFN entry for it and
 * the cache attribute of the resulting mapping is not something the OS can
 * reconcile with anything.  The guest-owned path avoids the question entirely.
 * Kept because it needs no FEAT_SET_WINDOW and no contiguous allocation, so it
 * is the fallback if either of those ever fails on hardware.
 */
#define APPLE_HVXFER_ATTACH_F_HOST_WINDOW 0x00000001u
/* Tear down an existing attachment first instead of failing with
 * STATUS_DEVICE_ALREADY_ATTACHED. */
#define APPLE_HVXFER_ATTACH_F_REATTACH 0x00000002u
/* Probe only: map the doorbell, read the identification block, report it, then
 * unmap.  Binds no window and issues no command.  This is the smallest
 * possible first contact with the hypervisor and is what a live bring-up
 * should try before anything else. */
#define APPLE_HVXFER_ATTACH_F_PROBE_ONLY 0x00000004u

typedef struct _APPLE_HVXFER_ATTACH_IN {
    UINT32 Version;      /* APPLE_HVXFER_ABI_VERSION */
    UINT32 Flags;        /* APPLE_HVXFER_ATTACH_F_* */
    UINT64 DoorbellBase; /* guest-physical, 16 KiB aligned, nonzero */
    UINT32 WindowSize;   /* 0 = 1 MiB default; rounded up to 16 KiB, capped */
    UINT32 Reserved;
} APPLE_HVXFER_ATTACH_IN, *PAPPLE_HVXFER_ATTACH_IN;

/* -- INFO (also the ATTACH output) --------------------------------------- */

#define APPLE_HVXFER_STATE_DETACHED 0u
#define APPLE_HVXFER_STATE_ATTACHED 1u

#define APPLE_HVXFER_WINDOW_NONE  0u /* probe-only, or detached */
#define APPLE_HVXFER_WINDOW_GUEST 1u /* contiguous cached allocation, SET_WINDOW */
#define APPLE_HVXFER_WINDOW_HOST  2u /* m1n1's own window, MmMapIoSpaceEx */

typedef struct _APPLE_HVXFER_INFO {
    UINT32 Version; /* APPLE_HVXFER_ABI_VERSION */
    UINT32 State;   /* APPLE_HVXFER_STATE_* */
    UINT64 DoorbellBase;

    /* Identification block, exactly as read from the doorbell.  Id is reported
     * even when it did not match, so a wrong base is diagnosable from one
     * call. */
    UINT32 Id;
    UINT32 ProtocolVersion;
    UINT32 Features;
    UINT32 PageSize;
    UINT32 ProbeReason; /* apple_hvxfer_probe_reason_t */
    UINT32 WindowMode;  /* APPLE_HVXFER_WINDOW_* */

    /* The window actually in use. */
    UINT64 WindowPhys;
    UINT32 WindowSize;
    UINT32 MaxXfer;

    /* Last completion, straight from the doorbell. */
    INT32 LastStatus;
    UINT32 LastResult;
    UINT32 DeviceSeq;    /* EL2's completed-command counter */
    UINT32 DeviceErrors; /* EL2's failed-command counter */

    /* Driver-side counters, so a client can tell "the host declined" from
     * "this driver never issued it". */
    UINT32 Commands;
    UINT32 LocalRejects;
    UINT64 BytesToGuest;
    UINT64 BytesToHost;
} APPLE_HVXFER_INFO, *PAPPLE_HVXFER_INFO;

/* -- COMMAND ------------------------------------------------------------- */

/* Write Name into the doorbell's NAME field before issuing.  Required for
 * OPEN; meaningless otherwise. */
#define APPLE_HVXFER_CMD_F_SET_NAME 0x00000001u
/* Copy Length bytes from immediately after APPLE_HVXFER_COMMAND_IN into
 * window[Offset..Offset+Length) BEFORE issuing.  For PUT. */
#define APPLE_HVXFER_CMD_F_COPY_IN 0x00000002u
/* Copy window[Offset..Offset+Result) to immediately after
 * APPLE_HVXFER_COMMAND_OUT AFTER a successful command.  For GET. */
#define APPLE_HVXFER_CMD_F_COPY_OUT 0x00000004u

/*
 * One IOCTL per window, not three.  Folding the payload copy into the same
 * call as the doorbell command matters because the control path for this
 * channel is the vUART -- the slow thing the channel exists to avoid -- so
 * every avoided round trip on the client side is worth more than the memcpy it
 * costs.  A 1 MiB GET is: one DeviceIoControl, one VM exit, one bulk move.
 *
 * The payload is METHOD_BUFFERED, i.e. it is copied through a system buffer.
 * That is one extra memcpy of a few hundred KB (microseconds) in exchange for
 * not mapping user pages into the kernel, and it keeps the failure modes to
 * "the allocation failed".
 */
typedef struct _APPLE_HVXFER_COMMAND_IN {
    UINT32 Version; /* APPLE_HVXFER_ABI_VERSION */
    UINT32 Command; /* HV_XFER_CMD_* : NOP/PING/OPEN/GET/PUT/CLOSE only */
    UINT32 Tag;     /* stream id; bit 31 at OPEN means guest->host */
    UINT32 Offset;  /* byte offset into the window */
    UINT32 Length;  /* byte count */
    UINT32 Flags;   /* APPLE_HVXFER_CMD_F_* */
    CHAR Name[APPLE_HVXFER_IOCTL_NAME_SIZE]; /* NUL-terminated ASCII */
    /* If Flags & COPY_IN: Length bytes follow here. */
} APPLE_HVXFER_COMMAND_IN, *PAPPLE_HVXFER_COMMAND_IN;

typedef struct _APPLE_HVXFER_COMMAND_OUT {
    UINT32 Version;
    INT32 Status;  /* HV_XFER_ST_* as reported by EL2 */
    UINT32 Result; /* bytes EL2 says it moved; 0 from GET means EOF */
    UINT32 DeviceSeq;
    UINT32 DeviceErrors;
    UINT32 Copied; /* bytes appended after this header */
    /* If Flags & COPY_OUT: Copied bytes follow here. */
} APPLE_HVXFER_COMMAND_OUT, *PAPPLE_HVXFER_COMMAND_OUT;
