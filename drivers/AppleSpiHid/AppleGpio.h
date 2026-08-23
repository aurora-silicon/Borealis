/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stdint.h>

typedef uint32_t
(*APPLE_GPIO_READ32)(
    void *Context,
    uint32_t Offset
    );

typedef void
(*APPLE_GPIO_WRITE32)(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    );

typedef void
(*APPLE_GPIO_STALL_US)(
    void *Context,
    uint32_t Microseconds
    );

typedef struct _APPLE_GPIO_IO {
    void *Context;
    APPLE_GPIO_READ32 Read32;
    APPLE_GPIO_WRITE32 Write32;
    APPLE_GPIO_STALL_US StallUs;
} APPLE_GPIO_IO;

typedef enum _APPLE_GPIO_STATUS {
    AppleGpioSuccess = 0,
    AppleGpioInvalidArgument
} APPLE_GPIO_STATUS;

APPLE_GPIO_STATUS
AppleGpioConfigureOutput(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    int Value
    );

APPLE_GPIO_STATUS
AppleGpioConfigureInput(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    );

APPLE_GPIO_STATUS
AppleGpioConfigureInterruptLevelLow(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    uint32_t Group
    );

APPLE_GPIO_STATUS
AppleGpioMaskInterrupt(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    );

APPLE_GPIO_STATUS
AppleGpioAcknowledgeInterrupt(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    );

int
AppleGpioInterruptIsPending(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    );

APPLE_GPIO_STATUS
AppleGpioSetValue(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    int Value
    );

int
AppleGpioGetValue(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    );

APPLE_GPIO_STATUS
AppleSpiHidReset(
    const APPLE_GPIO_IO *ApGpio,
    uint32_t EnablePin
    );
