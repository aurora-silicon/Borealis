/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_TODO_H
#define AGXKMD_TODO_H

/*
 * TODO_GPU(): the one macro every operation in this skeleton that cannot be
 * written or validated without a real M1/G13 (or M5 Pro/G17S) GPU routes
 * through. See ../../NEEDS-HARDWARE.md for the full ledger of what's behind
 * this macro and why, and README.md "Stub discipline" for the rule this
 * enforces.
 *
 * THIS FILE, LIKE EVERYTHING ELSE IN src/driver/, REQUIRES THE WINDOWS
 * DRIVER KIT (<ntddk.h> or <wdf.h> for NTSTATUS/DbgPrintEx) AND IS NOT
 * COMPILED, LINKED, OR OTHERWISE EXERCISED ON THIS HOST. See README.md
 * "Build reality".
 *
 * Three forms:
 *
 *   TODO_GPU_STATUS(name)              -- use where the enclosing function
 *     returns NTSTATUS and there is NO WDFREQUEST in scope to complete
 *     (device.c's PrepareHardware/D0Entry/D0Exit, firmware.c, uat.c,
 *     submit.c, power.c -- internal routines, not IRP dispatch). Traces
 *     which hardware operation was skipped and returns
 *     STATUS_NOT_IMPLEMENTED; the caller propagates that status normally.
 *
 *   TODO_GPU_IOCTL(name, Request)      -- use inside an `AgxkmdIoctl*`
 *     handler (ioctl_*.c), which OWNS completing its WDFREQUEST (ioctl.c's
 *     dispatcher does not complete requests it hands off to a handler).
 *     Traces, calls WdfRequestComplete(Request, STATUS_NOT_IMPLEMENTED),
 *     and returns STATUS_NOT_IMPLEMENTED -- so a handler can never fall
 *     through a TODO_GPU point without completing the request, exactly the
 *     bug this split exists to make structurally impossible.
 *
 *   TODO_GPU_VALUE(name, placeholder)  -- use in an expression context
 *     (e.g. initializing an out-parameter) where a caller needs *some*
 *     typed value to keep the surrounding code structurally compilable.
 *     `placeholder` must be a value already known to be safe/inert (0,
 *     NULL, an explicit sentinel) -- never a value that looks like it came
 *     from hardware.
 *
 * Grep for TODO_GPU_STATUS/TODO_GPU_IOCTL/TODO_GPU_VALUE as the literal
 * completion checklist for "make this driver touch real hardware": every
 * call site is named, cited against NEEDS-HARDWARE.md, and does nothing
 * else.
 */

#define AGXKMD_TRACE_TODO(name)                                                         \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,                                \
               "agxkmd: TODO_GPU: " name                                                 \
               " not implemented -- needs real AGX hardware/firmware, see"               \
               " NEEDS-HARDWARE.md\n")

#define TODO_GPU_STATUS(name)          \
    do {                               \
        AGXKMD_TRACE_TODO(name);       \
        return STATUS_NOT_IMPLEMENTED; \
    } while (0)

#define TODO_GPU_IOCTL(name, Request)                          \
    do {                                                       \
        AGXKMD_TRACE_TODO(name);                                \
        WdfRequestComplete((Request), STATUS_NOT_IMPLEMENTED); \
        return STATUS_NOT_IMPLEMENTED;                         \
    } while (0)

#define TODO_GPU_VALUE(name, placeholder) \
    (AGXKMD_TRACE_TODO(name), (placeholder))

#endif /* AGXKMD_TODO_H */
