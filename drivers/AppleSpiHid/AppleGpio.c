/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Apple GPIO helpers derived from Asahi Linux
 * drivers/pinctrl/pinctrl-apple-gpio.c. The SPI-HID reset timing is from
 * drivers/hid/spi-hid/spi-hid-apple-of.c.
 */

#include "AppleGpio.h"

#include <stddef.h>

#define APPLE_GPIO_DATA (1U << 0)
#define APPLE_GPIO_MODE_MASK (7U << 1)
#define APPLE_GPIO_MODE_OUTPUT (1U << 1)
#define APPLE_GPIO_MODE_INPUT_IRQ_LOW (3U << 1)
#define APPLE_GPIO_MODE_INPUT_IRQ_OFF (7U << 1)
#define APPLE_GPIO_PERIPHERAL_MASK (3U << 5)
#define APPLE_GPIO_INPUT_ENABLE (1U << 9)
#define APPLE_GPIO_INTERRUPT_GROUP_MASK (7U << 16)
#define APPLE_GPIO_INTERRUPT_GROUP_SHIFT 16U
#define APPLE_GPIO_INTERRUPT_GROUP_MAX 6U
#define APPLE_GPIO_INTERRUPT_STATUS_BASE 0x800U
#define APPLE_GPIO_INTERRUPT_GROUP_STRIDE 0x40U
#define APPLE_GPIO_PINS_PER_STATUS_REGISTER 32U
#define APPLE_GPIO_MAX_PINS 512U

static int
AppleGpioIoIsValid(
    const APPLE_GPIO_IO *Io
    )
{
    return Io != NULL && Io->Read32 != NULL && Io->Write32 != NULL;
}

static uint32_t
AppleGpioOffset(
    uint32_t Pin
    )
{
    return Pin * sizeof(uint32_t);
}

static int
AppleGpioPinIsValid(
    uint32_t Pin
    )
{
    return Pin < APPLE_GPIO_MAX_PINS;
}

static uint32_t
AppleGpioInterruptStatusOffset(
    uint32_t Pin,
    uint32_t Group
    )
{
    return APPLE_GPIO_INTERRUPT_STATUS_BASE +
        APPLE_GPIO_INTERRUPT_GROUP_STRIDE * Group +
        4U * (Pin / APPLE_GPIO_PINS_PER_STATUS_REGISTER);
}

static void
AppleGpioUpdate(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    uint32_t Clear,
    uint32_t Set
    )
{
    uint32_t offset = AppleGpioOffset(Pin);
    uint32_t value = Io->Read32(Io->Context, offset);

    value &= ~Clear;
    value |= Set;
    Io->Write32(Io->Context, offset, value);
}

APPLE_GPIO_STATUS
AppleGpioConfigureOutput(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    int Value
    )
{
    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return AppleGpioInvalidArgument;

    AppleGpioUpdate(Io, Pin,
                    APPLE_GPIO_PERIPHERAL_MASK | APPLE_GPIO_MODE_MASK |
                        APPLE_GPIO_DATA,
                    APPLE_GPIO_MODE_OUTPUT |
                        (Value ? APPLE_GPIO_DATA : 0));
    return AppleGpioSuccess;
}

APPLE_GPIO_STATUS
AppleGpioConfigureInput(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    )
{
    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return AppleGpioInvalidArgument;

    AppleGpioUpdate(Io, Pin,
                    APPLE_GPIO_PERIPHERAL_MASK | APPLE_GPIO_MODE_MASK |
                        APPLE_GPIO_DATA | APPLE_GPIO_INPUT_ENABLE,
                    APPLE_GPIO_MODE_INPUT_IRQ_OFF |
                        APPLE_GPIO_INPUT_ENABLE);
    return AppleGpioSuccess;
}

APPLE_GPIO_STATUS
AppleGpioConfigureInterruptLevelLow(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    uint32_t Group
    )
{
    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin) ||
        Group > APPLE_GPIO_INTERRUPT_GROUP_MAX)
        return AppleGpioInvalidArgument;

    AppleGpioUpdate(Io, Pin,
                    APPLE_GPIO_PERIPHERAL_MASK | APPLE_GPIO_MODE_MASK |
                        APPLE_GPIO_DATA | APPLE_GPIO_INPUT_ENABLE |
                        APPLE_GPIO_INTERRUPT_GROUP_MASK,
                    APPLE_GPIO_MODE_INPUT_IRQ_LOW |
                        APPLE_GPIO_INPUT_ENABLE |
                        (Group << APPLE_GPIO_INTERRUPT_GROUP_SHIFT));
    return AppleGpioSuccess;
}

APPLE_GPIO_STATUS
AppleGpioMaskInterrupt(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    )
{
    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return AppleGpioInvalidArgument;

    AppleGpioUpdate(Io, Pin, APPLE_GPIO_MODE_MASK,
                    APPLE_GPIO_MODE_INPUT_IRQ_OFF);
    return AppleGpioSuccess;
}

APPLE_GPIO_STATUS
AppleGpioAcknowledgeInterrupt(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    )
{
    uint32_t group;

    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return AppleGpioInvalidArgument;

    group = (Io->Read32(Io->Context, AppleGpioOffset(Pin)) &
             APPLE_GPIO_INTERRUPT_GROUP_MASK) >>
        APPLE_GPIO_INTERRUPT_GROUP_SHIFT;
    Io->Write32(Io->Context, AppleGpioInterruptStatusOffset(Pin, group),
                1U << (Pin % APPLE_GPIO_PINS_PER_STATUS_REGISTER));
    return AppleGpioSuccess;
}

int
AppleGpioInterruptIsPending(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    )
{
    uint32_t group;

    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return 0;

    group = (Io->Read32(Io->Context, AppleGpioOffset(Pin)) &
             APPLE_GPIO_INTERRUPT_GROUP_MASK) >>
        APPLE_GPIO_INTERRUPT_GROUP_SHIFT;
    return (Io->Read32(Io->Context,
                       AppleGpioInterruptStatusOffset(Pin, group)) &
            (1U << (Pin % APPLE_GPIO_PINS_PER_STATUS_REGISTER))) != 0;
}

APPLE_GPIO_STATUS
AppleGpioSetValue(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin,
    int Value
    )
{
    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return AppleGpioInvalidArgument;

    AppleGpioUpdate(Io, Pin, APPLE_GPIO_DATA,
                    Value ? APPLE_GPIO_DATA : 0);
    return AppleGpioSuccess;
}

int
AppleGpioGetValue(
    const APPLE_GPIO_IO *Io,
    uint32_t Pin
    )
{
    if (!AppleGpioIoIsValid(Io) || !AppleGpioPinIsValid(Pin))
        return 0;

    return (Io->Read32(Io->Context, AppleGpioOffset(Pin)) &
            APPLE_GPIO_DATA) != 0;
}

APPLE_GPIO_STATUS
AppleSpiHidReset(
    const APPLE_GPIO_IO *ApGpio,
    uint32_t EnablePin
    )
{
    APPLE_GPIO_STATUS status;

    if (!AppleGpioIoIsValid(ApGpio) || ApGpio->StallUs == NULL)
        return AppleGpioInvalidArgument;

    status = AppleGpioConfigureOutput(ApGpio, EnablePin, 1);
    if (status != AppleGpioSuccess)
        return status;
    ApGpio->StallUs(ApGpio->Context, 5000);

    status = AppleGpioSetValue(ApGpio, EnablePin, 0);
    if (status != AppleGpioSuccess)
        return status;
    ApGpio->StallUs(ApGpio->Context, 5000);

    status = AppleGpioSetValue(ApGpio, EnablePin, 1);
    if (status != AppleGpioSuccess)
        return status;
    ApGpio->StallUs(ApGpio->Context, 50000);
    return AppleGpioSuccess;
}
