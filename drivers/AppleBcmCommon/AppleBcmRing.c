/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleBcmRing.h"

int
AppleBcmRingInitialize(APPLE_BCM_RING *Ring, void *Buffer,
                       uint16_t Depth, uint16_t ItemSize)
{
    if (Ring == NULL || Buffer == NULL || Depth < 2 || ItemSize == 0)
        return 0;

    Ring->Buffer = (uint8_t *)Buffer;
    Ring->Depth = Depth;
    Ring->ItemSize = ItemSize;
    Ring->Read = 0;
    Ring->Write = 0;
    return 1;
}

uint16_t
AppleBcmRingReadable(const APPLE_BCM_RING *Ring)
{
    if (Ring->Write >= Ring->Read)
        return (uint16_t)(Ring->Write - Ring->Read);
    return (uint16_t)(Ring->Depth - Ring->Read + Ring->Write);
}

uint16_t
AppleBcmRingWritable(const APPLE_BCM_RING *Ring)
{
    return (uint16_t)(Ring->Depth - AppleBcmRingReadable(Ring) - 1);
}

void *
AppleBcmRingReserveWrite(APPLE_BCM_RING *Ring)
{
    void *item;

    if (AppleBcmRingWritable(Ring) == 0)
        return NULL;
    item = Ring->Buffer + (size_t)Ring->Write * Ring->ItemSize;
    Ring->Write = (uint16_t)((Ring->Write + 1) % Ring->Depth);
    return item;
}

const void *
AppleBcmRingPeekRead(const APPLE_BCM_RING *Ring)
{
    if (AppleBcmRingReadable(Ring) == 0)
        return NULL;
    return Ring->Buffer + (size_t)Ring->Read * Ring->ItemSize;
}

int
AppleBcmRingConsume(APPLE_BCM_RING *Ring)
{
    if (AppleBcmRingReadable(Ring) == 0)
        return 0;
    Ring->Read = (uint16_t)((Ring->Read + 1) % Ring->Depth);
    return 1;
}
