/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleSerial.h"

/*
 * hv_xfer bulk channel: the Windows end of m1n1's src/hv_xfer.c.
 *
 * WHAT IT IS FOR.  Pushing a driver package to this machine over the vUART
 * costs ~94 us per byte -- 62 seconds for 164 KB -- because the vUART is a
 * trapping stage-2 hook and every byte is a VM exit.  hv_xfer replaces that
 * with one VM exit per window: 10.6 MB/s out, 23.3 MB/s in, measured on this
 * hardware.  Nothing in this file touches the UART; the two live in the same
 * driver only because AppleSerial already binds ACPI\APPL8900 and a new
 * devnode would cost a boot to validate.
 *
 * THE COHERENCY DECISION, WHICH IS THE ONE THAT CAN CORRUPT DATA SILENTLY.
 * m1n1 maps all DRAM Normal write-back at EL2, and there is no S2FWB, so for
 * the combined stage-1/stage-2 attribute the GUEST's choice wins.  If the
 * guest maps the window write-back inner-shareable, EL2 and the guest are
 * coherent in hardware and no maintenance is needed; if the guest maps it
 * Device or non-cacheable, the two views diverge and the guest reads stale
 * bytes with no error anywhere.
 *
 * So the default window is a guest-owned buffer from
 * MmAllocateContiguousMemorySpecifyCacheNode(..., MmCached, ...) handed to EL2
 * with CMD_SET_WINDOW.  MmCached is Normal write-back inner-shareable on
 * ARM64 by definition, it is memory Windows itself owns and has a PFN entry
 * for, and it removes MmMapIoSpaceEx from the data path entirely.  EL2 also
 * applies `dc civac` over the touched range after every command, which is
 * lossless against a write-back guest mapping, so the two mechanisms agree
 * rather than fight.
 *
 * The alternative -- mapping m1n1's own window with MmMapIoSpaceEx -- is
 * implemented but off by default (APPLE_HVXFER_ATTACH_F_HOST_WINDOW), because
 * that window is DRAM deliberately absent from the guest's firmware memory
 * map: Windows has no PFN entry for it, so the cache attribute of the
 * resulting mapping is not something the OS can reconcile with anything, and
 * getting it wrong yields Device-memory semantics where this code does bulk
 * unaligned copies.  It is kept only as the fallback if FEAT_SET_WINDOW or a
 * contiguous allocation ever fails on hardware.
 *
 * BLOCKING.  The store to CMD parks the vCPU inside hv_exc_proxy() for the
 * whole host round trip -- tens of milliseconds for a full window.  m1n1
 * compensates CNTVOFF_EL2 across the stall (hv_exc.c), so Windows does not
 * see the time pass, but the store still must not happen at raised IRQL or
 * under a spin lock.  Hence the dedicated queue below: sequential, so only one
 * command is ever in flight against a single register file, and
 * WdfExecutionLevelPassive, so the framework guarantees PASSIVE_LEVEL rather
 * than this code merely hoping for it.
 */

#define HVXFER_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                 \
               "AppleHvXfer: " _format, __VA_ARGS__))

static const WCHAR AppleHvXferLinkName[] = L"\\DosDevices\\AppleHvXfer";

/* Smallest window worth retrying down to.  Below this a 164 KB package needs
 * more round trips than the channel saves, and an allocator that cannot find
 * 64 KiB contiguous is not going to find anything useful. */
#define APPLE_HVXFER_MIN_WINDOW 0x10000u

/* -- MMIO vtable --------------------------------------------------------- */

/*
 * 32-bit accesses only, and READ_REGISTER_ULONG/WRITE_REGISTER_ULONG rather
 * than volatile dereferences, so the compiler cannot merge, split, reorder or
 * elide a register access.  Width matters more than usual here: m1n1's
 * handle_xfer() refuses any register access that is not 4 or 8 bytes wide, and
 * a refused access becomes a stage-2 abort that parks the vCPU in the
 * hypervisor shell.  See AppleHvXferCore.h.
 */
static uint32_t
AppleHvXferRead32(
    void *Ctx,
    uint32_t Offset
    )
{
    PAPPLE_HVXFER_CONTEXT context = (PAPPLE_HVXFER_CONTEXT)Ctx;

    return (uint32_t)READ_REGISTER_ULONG(
        (volatile ULONG *)(context->Regs + Offset));
}

static VOID
AppleHvXferWrite32(
    void *Ctx,
    uint32_t Offset,
    uint32_t Value
    )
{
    PAPPLE_HVXFER_CONTEXT context = (PAPPLE_HVXFER_CONTEXT)Ctx;

    WRITE_REGISTER_ULONG((volatile ULONG *)(context->Regs + Offset),
                         (ULONG)Value);
}

static VOID
AppleHvXferBarrier(
    void *Ctx
    )
{
    UNREFERENCED_PARAMETER(Ctx);
    /* Orders the guest's ordinary cached stores into the window against the
     * doorbell store that hands the window to EL2, and the doorbell store
     * against the loads that read the result back. */
    KeMemoryBarrier();
}

static const apple_hvxfer_ops_t AppleHvXferOps = {
    AppleHvXferRead32,
    AppleHvXferWrite32,
    AppleHvXferBarrier,
};

/* -- lifecycle ----------------------------------------------------------- */

VOID
AppleHvXferInit(
    WDFDEVICE Device,
    PAPPLE_HVXFER_CONTEXT Context
    )
{
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING link;
    NTSTATUS status;

    Context->Available = FALSE;
    Context->Attached = FALSE;
    Context->WindowMode = APPLE_HVXFER_WINDOW_NONE;

    /*
     * Sequential dispatch is the serialisation: the doorbell is one register
     * file, and two threads interleaving OFF/LEN/CMD on it would produce a
     * transfer aimed at the wrong offset with no error anywhere.  A lock would
     * work too, but a sequential queue also gives correct behaviour for a
     * client that pipelines requests, and costs no code.
     *
     * PowerManaged so the framework drains and stops this queue before
     * EvtDeviceReleaseHardware runs; that is what makes teardown ordering
     * (RESET_WINDOW, then free the buffer, then unmap) safe without a lock.
     */
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleHvXferEvtIoDeviceControl;
    queueConfig.PowerManaged = WdfTrue;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    attributes.SynchronizationScope = WdfSynchronizationScopeQueue;

    status = WdfIoQueueCreate(Device, &queueConfig, &attributes,
                              &Context->Queue);
    if (!NT_SUCCESS(status)) {
        /*
         * Retry without the execution-level override rather than giving up.
         * A user-mode DeviceIoControl arrives at PASSIVE_LEVEL anyway; the
         * override only turns that from an observation into a guarantee, and
         * AppleHvXferEvtIoDeviceControl fails the request outright if it ever
         * runs higher. A degraded channel is worth more here than no channel,
         * because the alternative costs a boot to discover.
         */
        HVXFER_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=init passive queue failed status=0x%08x, retrying\n",
                   status);
        attributes.ExecutionLevel = WdfExecutionLevelInheritFromParent;
        status = WdfIoQueueCreate(Device, &queueConfig, &attributes,
                                  &Context->Queue);
    }
    if (!NT_SUCCESS(status)) {
        /* Fail soft: the serial port is unaffected and the channel simply
         * does not exist.  This is never a reason to fail EvtDeviceAdd. */
        HVXFER_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=init queue-create failed status=0x%08x\n", status);
        Context->Queue = NULL;
        return;
    }

    /*
     * A second symbolic link on the same device object, beside \DosDevices\COM1.
     * The client then opens \\.\AppleHvXfer and does not have to know or care
     * what COM number this port got, and does not have to enumerate a device
     * interface from PowerShell.  The device is not exclusive, so this does not
     * interfere with whatever already holds the console open.
     *
     * Failure is not fatal: \\.\COM1 reaches the same device object and the
     * same IOCTLs.
     */
    RtlInitUnicodeString(&link, AppleHvXferLinkName);
    status = WdfDeviceCreateSymbolicLink(Device, &link);
    if (!NT_SUCCESS(status))
        HVXFER_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=init symlink failed status=0x%08x (use \\\\.\\COM1)\n",
                   status);

    Context->Available = TRUE;
    HVXFER_LOG(DPFLTR_INFO_LEVEL, "stage=init available abi=%u\n",
               APPLE_HVXFER_ABI_VERSION);
}

/*
 * Release everything an attach acquired, in the only order that is safe.
 *
 * RESET_WINDOW FIRST.  While a guest-owned window is bound, EL2 holds the
 * physical address of this driver's buffer and the host end will DMA into it
 * on the next command.  Freeing the buffer while that binding stands would
 * leave the hypervisor with a pointer into memory Windows has reused.
 * RESET_WINDOW is EL2-local -- no host round trip, no way to fail -- and
 * rebinds the channel to m1n1's own carve-out.
 */
VOID
AppleHvXferTeardown(
    PAPPLE_HVXFER_CONTEXT Context
    )
{
    if (Context->Regs != NULL && Context->WindowMode == APPLE_HVXFER_WINDOW_GUEST)
        apple_hvxfer_reset_window(&AppleHvXferOps, Context);

    if (Context->WindowMode == APPLE_HVXFER_WINDOW_HOST &&
        Context->Window != NULL)
        MmUnmapIoSpace(Context->Window, Context->WindowSize);

    if (Context->WindowAlloc != NULL)
        MmFreeContiguousMemorySpecifyCache(Context->WindowAlloc,
                                           Context->WindowAllocSize, MmCached);

    if (Context->Regs != NULL)
        MmUnmapIoSpace(Context->Regs, APPLE_HVXFER_REGS_SIZE);

    Context->Regs = NULL;
    Context->Window = NULL;
    Context->WindowAlloc = NULL;
    Context->WindowAllocSize = 0;
    Context->WindowPhys = 0;
    Context->WindowSize = 0;
    Context->WindowMode = APPLE_HVXFER_WINDOW_NONE;
    Context->MaxXfer = 0;
    Context->Attached = FALSE;
    /* DoorbellBase, Id, ProtocolVersion and ProbeReason are deliberately NOT
     * cleared: they are what IOCTL_APPLE_HVXFER_INFO reports after a failed
     * attach, which is how a wrong base is diagnosed in one call. Nothing
     * reads them back as state -- ATTACH always requires an explicit base. */
}

/* -- attach -------------------------------------------------------------- */

/*
 * Allocate the guest-owned window.
 *
 * Over-allocated by one 16 KiB page because Windows' granule is 4 KiB and
 * EL2's is 16 KiB, so a contiguous allocation is only 4 KiB aligned in
 * general; apple_hvxfer_align_window() picks the first 16 KiB aligned
 * PHYSICAL offset inside it.  Aligning the virtual address instead would be a
 * silent bug -- VA and PA are congruent only modulo 4 KiB.
 *
 * Retries at halved sizes because a 1 MiB physically contiguous non-paged
 * allocation is a real ask on a machine that has been up for a while, and a
 * 256 KiB window still turns a 164 KB package into a single transfer.
 */
static NTSTATUS
AppleHvXferAllocateWindow(
    PAPPLE_HVXFER_CONTEXT Context,
    ULONG Requested
    )
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    ULONG want = apple_hvxfer_window_size(Requested);

    lowest.QuadPart = 0;
    highest.QuadPart = MAXLONGLONG;
    boundary.QuadPart = 0;

    for (;;) {
        SIZE_T allocSize = (SIZE_T)want + APPLE_HVXFER_ALIGN_SLACK;
        PVOID base;
        uint32_t offset = 0;
        uint32_t size = 0;

        base = MmAllocateContiguousMemorySpecifyCacheNode(
            allocSize, lowest, highest, boundary, MmCached, MM_ANY_NODE_OK);
        if (base != NULL) {
            physical = MmGetPhysicalAddress(base);
            if (apple_hvxfer_align_window((uint64_t)physical.QuadPart,
                                          (uint32_t)allocSize, want, &offset,
                                          &size)) {
                Context->WindowAlloc = base;
                Context->WindowAllocSize = allocSize;
                Context->Window = (PUCHAR)base + offset;
                Context->WindowPhys = (ULONGLONG)physical.QuadPart + offset;
                Context->WindowSize = size;
                /* Zeroed so a short GET can never hand the client whatever the
                 * previous owner of this pool left behind. */
                RtlZeroMemory(Context->Window, size);
                return STATUS_SUCCESS;
            }
            /* Cannot happen with the slack above; treat as a failure of this
             * size rather than trusting the arithmetic. */
            MmFreeContiguousMemorySpecifyCache(base, allocSize, MmCached);
        }

        if (want <= APPLE_HVXFER_MIN_WINDOW)
            break;
        want /= 2u;
        if (want < APPLE_HVXFER_MIN_WINDOW)
            want = APPLE_HVXFER_MIN_WINDOW;
        HVXFER_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=attach contiguous alloc failed, retrying at %lu\n",
                   want);
    }

    return STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleHvXferFillInfo(
    PAPPLE_HVXFER_CONTEXT Context,
    PAPPLE_HVXFER_INFO Info
    )
{
    RtlZeroMemory(Info, sizeof(*Info));
    Info->Version = APPLE_HVXFER_ABI_VERSION;
    Info->State = Context->Attached ? APPLE_HVXFER_STATE_ATTACHED
                                    : APPLE_HVXFER_STATE_DETACHED;
    Info->DoorbellBase = Context->DoorbellBase;
    Info->Id = Context->Id;
    Info->ProtocolVersion = Context->ProtocolVersion;
    Info->Features = Context->Features;
    Info->PageSize = Context->PageSize;
    Info->ProbeReason = Context->ProbeReason;
    Info->WindowMode = Context->WindowMode;
    Info->WindowPhys = Context->WindowPhys;
    Info->WindowSize = Context->WindowSize;
    Info->MaxXfer = Context->MaxXfer;
    Info->LastStatus = Context->LastStatus;
    Info->LastResult = Context->LastResult;
    Info->DeviceSeq = Context->DeviceSeq;
    Info->DeviceErrors = Context->DeviceErrors;
    Info->Commands = Context->Commands;
    Info->LocalRejects = Context->LocalRejects;
    Info->BytesToGuest = Context->BytesToGuest;
    Info->BytesToHost = Context->BytesToHost;
}

static NTSTATUS
AppleHvXferAttach(
    PAPPLE_HVXFER_CONTEXT Context,
    const APPLE_HVXFER_ATTACH_IN *In
    )
{
    PHYSICAL_ADDRESS doorbell;
    apple_hvxfer_probe_t probe;
    NTSTATUS status;

    if (Context->Attached) {
        if ((In->Flags & APPLE_HVXFER_ATTACH_F_REATTACH) == 0)
            return STATUS_INVALID_DEVICE_STATE;
        AppleHvXferTeardown(Context);
    }

    /*
     * The base is required, is never read from the registry, and is never
     * remembered across a detach.  That is the whole safety interlock for this
     * feature: on a boot where the operator did not enable hv_xfer in m1n1,
     * this physical address is not mapped into the guest at all, and reading
     * it takes a stage-2 abort that parks the vCPU in the hypervisor shell.
     * No amount of care inside Windows can make that first read safe, so the
     * only defence is that it cannot happen without a deliberate, per-session
     * act by an operator who watched m1n1 print the address this boot.  A
     * persisted registry value would silently re-arm that hazard on every
     * later boot, which is exactly why there isn't one.
     */
    if (In->DoorbellBase == 0 ||
        (In->DoorbellBase & (APPLE_HVXFER_REGS_SIZE - 1)) != 0)
        return STATUS_INVALID_PARAMETER;

    doorbell.QuadPart = (LONGLONG)In->DoorbellBase;
    Context->Regs = (PUCHAR)MmMapIoSpaceEx(doorbell, APPLE_HVXFER_REGS_SIZE,
                                           PAGE_READWRITE | PAGE_NOCACHE);
    if (Context->Regs == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Context->DoorbellBase = In->DoorbellBase;

    /* First contact.  Reads only; executes no command and writes nothing, so
     * a base that decodes to some other emulated device is not disturbed. */
    if (!apple_hvxfer_probe(&AppleHvXferOps, Context, &probe)) {
        /* Record the WHOLE identification block, not just the part that
         * failed. apple_hvxfer_probe() zeroes the fields it did not reach, so
         * a failed re-attach at a wrong base cannot leave the previous
         * device's Features and PageSize standing beside the new Id -- which
         * would be misleading in exactly the situation this reporting is for. */
        Context->Id = probe.id;
        Context->ProtocolVersion = probe.version;
        Context->Features = probe.features;
        Context->PageSize = probe.page_size;
        Context->ProbeReason = (ULONG)probe.reason;
        HVXFER_LOG(DPFLTR_ERROR_LEVEL,
                   "stage=attach probe failed base=0x%llx id=0x%08x reason=%u\n",
                   In->DoorbellBase, probe.id, (ULONG)probe.reason);
        AppleHvXferTeardown(Context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Context->Id = probe.id;
    Context->ProtocolVersion = probe.version;
    Context->Features = probe.features;
    Context->PageSize = probe.page_size;
    Context->ProbeReason = (ULONG)probe.reason;
    Context->Attached = TRUE;
    Context->WindowMode = APPLE_HVXFER_WINDOW_NONE;

    if ((In->Flags & APPLE_HVXFER_ATTACH_F_PROBE_ONLY) != 0) {
        /*
         * Stop here, doorbell mapped and no window bound.  This is the
         * intended first step on hardware: it proves the address, the ID, the
         * version and the stage-2 mapping without executing a single command,
         * and it leaves PING -- which needs no window -- as the next
         * independent test.
         */
        HVXFER_LOG(DPFLTR_INFO_LEVEL,
                   "stage=attach probe-only base=0x%llx features=0x%x\n",
                   In->DoorbellBase, probe.features);
        return STATUS_SUCCESS;
    }

    if ((In->Flags & APPLE_HVXFER_ATTACH_F_HOST_WINDOW) != 0) {
        PHYSICAL_ADDRESS window;

        /* Not the default: see the coherency note at the top of this file. */
        window.QuadPart = (LONGLONG)probe.win_phys;
        Context->Window = (PUCHAR)MmMapIoSpaceEx(window, probe.win_size,
                                                 PAGE_READWRITE);
        if (Context->Window == NULL) {
            AppleHvXferTeardown(Context);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Context->WindowPhys = probe.win_phys;
        Context->WindowSize = probe.win_size;
        Context->WindowMode = APPLE_HVXFER_WINDOW_HOST;
    } else {
        int32_t bound;

        if ((probe.features & APPLE_HVXFER_FEAT_SET_WINDOW) == 0) {
            HVXFER_LOG(DPFLTR_ERROR_LEVEL,
                       "stage=attach host lacks SET_WINDOW (features=0x%x)\n",
                       probe.features);
            AppleHvXferTeardown(Context);
            return STATUS_NOT_SUPPORTED;
        }

        status = AppleHvXferAllocateWindow(Context, In->WindowSize);
        if (!NT_SUCCESS(status)) {
            AppleHvXferTeardown(Context);
            return status;
        }

        /*
         * Mark the window as ours BEFORE asking EL2 to bind it, so that every
         * exit from here runs teardown's RESET_WINDOW.
         *
         * This is not bookkeeping tidiness. apple_hvxfer_set_window() can fail
         * two ways: EL2 refused the range (nothing is bound), or EL2 bound it
         * and then reported a different range back. In the second case EL2 IS
         * holding the physical address of the buffer about to be freed, and a
         * teardown that skipped RESET_WINDOW would leave the hypervisor
         * pointing into memory Windows has reused. RESET_WINDOW is EL2-local
         * and cannot fail, so issuing it when nothing was bound costs nothing.
         */
        Context->WindowMode = APPLE_HVXFER_WINDOW_GUEST;
        bound = apple_hvxfer_set_window(&AppleHvXferOps, Context,
                                        Context->WindowPhys,
                                        Context->WindowSize);
        Context->LastStatus = bound;
        if (bound != APPLE_HVXFER_ST_OK) {
            HVXFER_LOG(DPFLTR_ERROR_LEVEL,
                       "stage=attach SET_WINDOW refused phys=0x%llx size=%lu "
                       "status=%d (%s)\n",
                       Context->WindowPhys, Context->WindowSize, bound,
                       apple_hvxfer_status_name(bound));
            AppleHvXferTeardown(Context);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }

    Context->MaxXfer =
        (ULONG)AppleHvXferRead32(Context, APPLE_HVXFER_REG_MAX_XFER);

    HVXFER_LOG(DPFLTR_INFO_LEVEL,
               "stage=attach base=0x%llx window=0x%llx+%lu mode=%lu max=%lu\n",
               Context->DoorbellBase, Context->WindowPhys, Context->WindowSize,
               Context->WindowMode, Context->MaxXfer);
    return STATUS_SUCCESS;
}

/* -- command ------------------------------------------------------------- */

static NTSTATUS
AppleHvXferCommand(
    PAPPLE_HVXFER_CONTEXT Context,
    WDFREQUEST Request,
    size_t InputLength,
    size_t OutputLength,
    size_t *Bytes
    )
{
    APPLE_HVXFER_COMMAND_IN in;
    APPLE_HVXFER_COMMAND_OUT out;
    apple_hvxfer_request_t req;
    apple_hvxfer_completion_t done;
    apple_hvxfer_check_t check;
    PUCHAR buffer;
    size_t bufferLength;
    ULONG copied = 0;
    NTSTATUS status;
    uint32_t i;

    if (InputLength < sizeof(in) || OutputLength < sizeof(out))
        return STATUS_BUFFER_TOO_SMALL;

    /*
     * METHOD_BUFFERED means the input and the output are THE SAME system
     * buffer.  Everything that reads the input therefore happens before
     * anything writes the output: the header is copied to the stack here, and
     * a COPY_IN payload is moved into the window before the completion header
     * is built.  Getting this backwards would corrupt the payload with the
     * reply.
     */
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(in),
                                           (PVOID *)&buffer, &bufferLength);
    if (!NT_SUCCESS(status))
        return status;
    RtlCopyMemory(&in, buffer, sizeof(in));

    if (in.Version != APPLE_HVXFER_ABI_VERSION)
        return STATUS_REVISION_MISMATCH;
    if (!Context->Attached || Context->Regs == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /*
     * SET_WINDOW and RESET_WINDOW are deliberately not reachable from user
     * mode.  They change which physical range EL2 will DMA into, and this
     * driver's own bookkeeping is the only thing that knows which buffer it
     * owns; letting a client move the window out from under that would point
     * the hypervisor at memory nothing is holding.
     */
    if (in.Command != APPLE_HVXFER_CMD_NOP &&
        in.Command != APPLE_HVXFER_CMD_PING &&
        in.Command != APPLE_HVXFER_CMD_OPEN &&
        in.Command != APPLE_HVXFER_CMD_GET &&
        in.Command != APPLE_HVXFER_CMD_PUT &&
        in.Command != APPLE_HVXFER_CMD_CLOSE)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(&req, sizeof(req));
    req.cmd = in.Command;
    req.tag = in.Tag;
    req.off = in.Offset;
    req.len = in.Length;
    req.set_name = (in.Flags & APPLE_HVXFER_CMD_F_SET_NAME) != 0;
    for (i = 0; i < APPLE_HVXFER_NAME_SIZE; i++)
        req.name[i] = in.Name[i];
    /* The client's Name need not be terminated; the doorbell field is fixed
     * width and NUL-padded, so force the terminator rather than trusting it. */
    req.name[APPLE_HVXFER_NAME_SIZE - 1] = '\0';

    check = apple_hvxfer_check(&req, Context->WindowSize, Context->MaxXfer);
    if (check != APPLE_HVXFER_CHECK_OK) {
        Context->LocalRejects++;
        HVXFER_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=command rejected locally cmd=%lu check=%u\n",
                   in.Command, (ULONG)check);
        return STATUS_INVALID_PARAMETER;
    }

    if ((in.Flags & (APPLE_HVXFER_CMD_F_COPY_IN |
                     APPLE_HVXFER_CMD_F_COPY_OUT)) != 0) {
        /*
         * The payload copy is bounded independently of the command, not as a
         * side effect of validating it. apple_hvxfer_check() constrains
         * OFF/LEN only for GET and PUT -- a client that set COPY_IN on a PING
         * would otherwise reach the RtlCopyMemory below with an unvalidated
         * offset and length, and the destination is a kernel buffer.
         */
        if (Context->Window == NULL || Context->WindowSize == 0)
            return STATUS_INVALID_DEVICE_STATE;
        if (in.Length == 0 || in.Offset >= Context->WindowSize ||
            in.Length > Context->WindowSize - in.Offset)
            return STATUS_INVALID_PARAMETER;
    }

    if ((in.Flags & APPLE_HVXFER_CMD_F_COPY_IN) != 0) {
        if (InputLength < sizeof(in) + in.Length ||
            bufferLength < sizeof(in) + in.Length)
            return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Context->Window + in.Offset, buffer + sizeof(in),
                      in.Length);
    }

    if ((in.Flags & APPLE_HVXFER_CMD_F_COPY_OUT) != 0) {
        /* The client must size the output for the LEN it asked for; the
         * command has no way to shrink its answer after the fact. */
        if (OutputLength < sizeof(out) + in.Length)
            return STATUS_BUFFER_TOO_SMALL;
    }

    Context->Commands++;
    apple_hvxfer_issue(&AppleHvXferOps, Context, &req, &done);

    Context->LastStatus = done.status;
    Context->LastResult = done.result;
    Context->DeviceSeq = done.seq;
    Context->DeviceErrors = done.errors;

    /* Counted after the command, not after staging the payload, so
     * BytesToHost and BytesToGuest both mean "the host actually took/gave
     * this many". A declined PUT staged bytes into the window that never
     * left the machine, and counting those would make the two numbers
     * mean different things. */
    if ((in.Flags & APPLE_HVXFER_CMD_F_COPY_IN) != 0 &&
        done.status == APPLE_HVXFER_ST_OK)
        Context->BytesToHost += done.result;

    /* Output only from here on: the input buffer is now dead. */
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(out),
                                            (PVOID *)&buffer, &bufferLength);
    if (!NT_SUCCESS(status))
        return status;

    if ((in.Flags & APPLE_HVXFER_CMD_F_COPY_OUT) != 0 &&
        done.status == APPLE_HVXFER_ST_OK && done.result != 0) {
        /* EL2 reports what it actually moved; clamp against what was asked
         * for anyway, because a host that answered with more than the window
         * length must not be allowed to size a copy. */
        copied = done.result > in.Length ? in.Length : done.result;
        if (bufferLength < sizeof(out) + copied)
            copied = 0;
        if (copied != 0) {
            RtlCopyMemory(buffer + sizeof(out), Context->Window + in.Offset,
                          copied);
            Context->BytesToGuest += copied;
        }
    }

    RtlZeroMemory(&out, sizeof(out));
    out.Version = APPLE_HVXFER_ABI_VERSION;
    out.Status = done.status;
    out.Result = done.result;
    out.DeviceSeq = done.seq;
    out.DeviceErrors = done.errors;
    out.Copied = copied;
    RtlCopyMemory(buffer, &out, sizeof(out));

    *Bytes = sizeof(out) + copied;
    return STATUS_SUCCESS;
}

/* -- dispatch ------------------------------------------------------------ */

BOOLEAN
AppleHvXferOwnsIoctl(
    ULONG IoControlCode
    )
{
    switch (IoControlCode) {
    case IOCTL_APPLE_HVXFER_ATTACH:
    case IOCTL_APPLE_HVXFER_DETACH:
    case IOCTL_APPLE_HVXFER_INFO:
    case IOCTL_APPLE_HVXFER_COMMAND:
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * Takes ownership of the request in every case, so the caller must return
 * immediately. When the channel is unavailable the request is completed here
 * with STATUS_NOT_SUPPORTED rather than being handed back, because the caller
 * would otherwise answer STATUS_INVALID_DEVICE_REQUEST -- which reads as "this
 * is not a control code I know" and would send a bring-up session looking for
 * a version mismatch instead of a queue that failed to create.
 */
BOOLEAN
AppleHvXferForward(
    PAPPLE_HVXFER_CONTEXT Context,
    WDFREQUEST Request
    )
{
    NTSTATUS status;

    if (!Context->Available || Context->Queue == NULL) {
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return TRUE;
    }

    status = WdfRequestForwardToIoQueue(Request, Context->Queue);
    if (!NT_SUCCESS(status)) {
        HVXFER_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=dispatch forward failed status=0x%08x\n", status);
        WdfRequestComplete(Request, status);
    }
    return TRUE;
}

VOID
AppleHvXferEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SERIAL_CONTEXT serial = AppleSerialGetContext(device);
    PAPPLE_HVXFER_CONTEXT context = &serial->HvXfer;
    size_t bytes = 0;
    NTSTATUS status;

    /*
     * The queue is WdfExecutionLevelPassive, so this is guaranteed.  Checked
     * anyway because every path below either blocks in EL2 for tens of
     * milliseconds or calls an API that requires PASSIVE_LEVEL, and failing
     * the request is infinitely better than the bugcheck that would follow.
     */
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_HVXFER_ATTACH: {
        APPLE_HVXFER_ATTACH_IN in;
        PVOID inBuffer;
        PAPPLE_HVXFER_INFO info;
        size_t length;

        if (InputBufferLength < sizeof(in) ||
            OutputBufferLength < sizeof(*info)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(in), &inBuffer,
                                               &length);
        if (!NT_SUCCESS(status))
            break;
        /* Same shared-system-buffer rule as AppleHvXferCommand(): copy the
         * input out before anything writes the reply. */
        RtlCopyMemory(&in, inBuffer, sizeof(in));
        if (in.Version != APPLE_HVXFER_ABI_VERSION) {
            status = STATUS_REVISION_MISMATCH;
            break;
        }

        status = AppleHvXferAttach(context, &in);

        /*
         * The identification block is returned even when the attach failed --
         * that is what makes a wrong doorbell base diagnosable in one call.
         * `bytes` is therefore set unconditionally: for a buffered IOCTL the
         * I/O manager copies Information bytes back to the caller without
         * gating on status, so leaving it zero on failure would return the
         * caller nothing at all and force a second INFO round trip over the
         * vUART to find out what the Id actually was.
         */
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
                Request, sizeof(*info), (PVOID *)&info, &length))) {
            AppleHvXferFillInfo(context, info);
            bytes = sizeof(*info);
        }
        break;
    }

    case IOCTL_APPLE_HVXFER_DETACH:
        AppleHvXferTeardown(context);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_HVXFER_INFO: {
        PAPPLE_HVXFER_INFO info;
        size_t length;

        if (OutputBufferLength < sizeof(*info)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*info),
                                                (PVOID *)&info, &length);
        if (!NT_SUCCESS(status))
            break;
        AppleHvXferFillInfo(context, info);
        bytes = sizeof(*info);
        break;
    }

    case IOCTL_APPLE_HVXFER_COMMAND:
        status = AppleHvXferCommand(context, Request, InputBufferLength,
                                    OutputBufferLength, &bytes);
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
