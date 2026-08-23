/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#include "../AppleGpio.h"

#include <assert.h>
#include <stdio.h>

typedef struct _FAKE_GPIO {
    uint32_t Registers[1024];
    uint32_t WriteOffsets[8];
    uint32_t Writes[8];
    uint32_t WriteCount;
    uint32_t Stalls[8];
    uint32_t StallCount;
} FAKE_GPIO;

static uint32_t
FakeRead32(
    void *Context,
    uint32_t Offset
    )
{
    FAKE_GPIO *fake = Context;

    return fake->Registers[Offset / 4];
}

static void
FakeWrite32(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    )
{
    FAKE_GPIO *fake = Context;

    fake->Registers[Offset / 4] = Value;
    if (fake->WriteCount < 8) {
        fake->WriteOffsets[fake->WriteCount] = Offset;
        fake->Writes[fake->WriteCount++] = Value;
    }
}

static void
FakeStallUs(
    void *Context,
    uint32_t Microseconds
    )
{
    FAKE_GPIO *fake = Context;

    if (fake->StallCount < 8)
        fake->Stalls[fake->StallCount++] = Microseconds;
}

static APPLE_GPIO_IO
MakeIo(
    FAKE_GPIO *Fake
    )
{
    APPLE_GPIO_IO io = { Fake, FakeRead32, FakeWrite32, FakeStallUs };

    return io;
}

static void
TestDirectionAndValue(void)
{
    FAKE_GPIO fake = { 0 };
    APPLE_GPIO_IO io = MakeIo(&fake);
    const uint32_t preserved = (1U << 15) | (5U << 16);

    fake.Registers[194] = preserved | (3U << 5) | (6U << 1);
    assert(AppleGpioConfigureOutput(&io, 194, 1) == AppleGpioSuccess);
    assert(fake.Registers[194] == (preserved | (1U << 1) | 1U));
    assert(AppleGpioGetValue(&io, 194));

    assert(AppleGpioSetValue(&io, 194, 0) == AppleGpioSuccess);
    assert(fake.Registers[194] == (preserved | (1U << 1)));
    assert(!AppleGpioGetValue(&io, 194));

    assert(AppleGpioConfigureInput(&io, 194) == AppleGpioSuccess);
    assert(fake.Registers[194] == (preserved | (7U << 1) | (1U << 9)));
}

static void
TestLevelLowInterrupt(void)
{
    FAKE_GPIO fake = { 0 };
    APPLE_GPIO_IO io = MakeIo(&fake);
    const uint32_t preserved = (1U << 15) | (2U << 7);

    fake.Registers[6] = preserved | (3U << 5) | (7U << 1) |
        (5U << 16) | 1U;
    assert(AppleGpioConfigureInterruptLevelLow(&io, 6, 0) ==
           AppleGpioSuccess);
    assert(fake.Registers[6] ==
           (preserved | (3U << 1) | (1U << 9)));

    fake.Registers[0x800 / 4] = 1U << 6;
    assert(AppleGpioInterruptIsPending(&io, 6));
    assert(AppleGpioAcknowledgeInterrupt(&io, 6) == AppleGpioSuccess);
    assert(fake.WriteOffsets[fake.WriteCount - 1] == 0x800);
    assert(fake.Writes[fake.WriteCount - 1] == (1U << 6));

    assert(AppleGpioMaskInterrupt(&io, 6) == AppleGpioSuccess);
    assert((fake.Registers[6] & (7U << 1)) == (7U << 1));

    assert(AppleGpioConfigureInterruptLevelLow(&io, 38, 2) ==
           AppleGpioSuccess);
    fake.Registers[0x884 / 4] = 1U << 6;
    assert(AppleGpioInterruptIsPending(&io, 38));
    assert(AppleGpioAcknowledgeInterrupt(&io, 38) == AppleGpioSuccess);
    assert(fake.WriteOffsets[fake.WriteCount - 1] == 0x884);
    assert(fake.Writes[fake.WriteCount - 1] == (1U << 6));

    assert(AppleGpioConfigureInterruptLevelLow(&io, 6, 8) ==
           AppleGpioInvalidArgument);
}

static void
TestResetSequence(void)
{
    FAKE_GPIO fake = { 0 };
    APPLE_GPIO_IO io = MakeIo(&fake);

    assert(AppleSpiHidReset(&io, 194) == AppleGpioSuccess);
    assert(fake.WriteCount == 3);
    assert((fake.Writes[0] & 1U) != 0);
    assert((fake.Writes[1] & 1U) == 0);
    assert((fake.Writes[2] & 1U) != 0);
    assert(fake.StallCount == 3);
    assert(fake.Stalls[0] == 5000);
    assert(fake.Stalls[1] == 5000);
    assert(fake.Stalls[2] == 50000);
}

static void
TestInvalidPin(void)
{
    FAKE_GPIO fake = { 0 };
    APPLE_GPIO_IO io = MakeIo(&fake);

    assert(AppleGpioConfigureOutput(&io, UINT32_MAX, 1) ==
           AppleGpioInvalidArgument);
    assert(fake.WriteCount == 0);
}

int
main(void)
{
    TestDirectionAndValue();
    TestLevelLowInterrupt();
    TestResetSequence();
    TestInvalidPin();
    puts("AppleGpio tests passed");
    return 0;
}
