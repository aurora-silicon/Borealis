/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_LID_ANGLE_IOCTL_H
#define NTASI_APPLE_LID_ANGLE_IOCTL_H

/*
 * AppleLidAngle's read-only consumer interface.
 *
 * WHY THIS EXISTS
 * ===============
 * drivers/AuroraPlatformPower is the platform's lid *policy* owner: it decides
 * whether a hinge angle means "the lid is shut, ask Windows to sleep".  It is
 * deliberately not this driver, because that policy also has to arbitrate the
 * SMC's binary lid switch (MSLD) -- a completely different transport -- and
 * because this driver must keep working, and keep producing evidence, on a
 * machine where no sleep policy is installed at all.
 *
 * So this header is the whole seam between them: one device interface, one
 * IOCTL, one fixed-size snapshot, no writes.  Nothing a consumer can send
 * through it can change what this driver does to the coprocessor.  That is a
 * hard property, not a convention: AppleLidAngle issues no EPIC calls at all
 * (README.md, "Nothing has to be sent to start it"), and adding a control path
 * here would be the first thing to break it.
 *
 * THERE IS NO TIMESTAMP IN THE SNAPSHOT, ON PURPOSE
 * =================================================
 * Staleness is the consumer's problem, computed from `SamplesReceived`, which
 * only ever increases.  A consumer that polls and sees the counter frozen
 * knows the coprocessor stopped talking, and it knows it *in its own clock*.
 * Putting a timestamp here would mean writing to the sample path in
 * AppleLidAngleHw.c, which is the file drivers/AppleAopBus is refactoring; the
 * counter is already there and costs that file nothing.
 */

#include <initguid.h>

/* {6E1A2C57-4A0B-4E8D-9E3A-1B2C4D5E6F70} */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_LID_ANGLE,
            0x6e1a2c57, 0x4a0b, 0x4e8d, 0x9e, 0x3a, 0x1b, 0x2c, 0x4d, 0x5e, 0x6f, 0x70);

#define APPLE_LID_ANGLE_DEVICE_TYPE 0x8a33u

#define IOCTL_APPLE_LID_ANGLE_GET_STATE \
    CTL_CODE(APPLE_LID_ANGLE_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define APPLE_LID_ANGLE_STATE_VERSION 1u

/* Flags. */
#define APPLE_LID_ANGLE_STATE_FLAG_HARDWARE_READY 0x00000001u /* PrepareHardware ran */
#define APPLE_LID_ANGLE_STATE_FLAG_SERVICE_BOUND  0x00000002u /* "las" was announced */
#define APPLE_LID_ANGLE_STATE_FLAG_HAVE_SAMPLE    0x00000004u /* at least one sample */
#define APPLE_LID_ANGLE_STATE_FLAG_SCALE_DEFAULT  0x00000008u /* raw->centideg is 100/1+0 */
#define APPLE_LID_ANGLE_STATE_FLAG_EVER_CLAMPED   0x00000010u /* the map saturated at
                                                               * least once -- the
                                                               * signature of a wrong
                                                               * scale */

/*
 * Fixed layout, little-endian, no padding surprises: every field is naturally
 * aligned and the total is a multiple of 8.  A consumer that gets a shorter
 * buffer back is talking to an older driver and must refuse rather than guess.
 */
typedef struct _APPLE_LID_ANGLE_STATE_OUT {
    ULONG Version;      /* APPLE_LID_ANGLE_STATE_VERSION */
    ULONG Flags;

    ULONG RawAngle;      /* payload[1], 0..255 */
    LONG  Centidegrees;  /* the parameterised affine map applied to RawAngle */

    ULONGLONG SamplesReceived;  /* monotonic; the consumer's staleness clock */
    ULONGLONG SamplesPublished;
    ULONGLONG SamplesMalformed;

    ULONG ObservedRawMin;  /* 0..255, or 0/0 when nothing was ever observed */
    ULONG ObservedRawMax;

    LONG  ScaleNumerator;
    LONG  ScaleDenominator;
    LONG  ScaleOffsetCentidegrees;

    ULONG SensorState;  /* enum ntasi_las_sensor_state */
    ULONG LasEndpoint;  /* 0 when no "las" service was bound */
    ULONG LasChannel;
    ULONG ServicesAnnounced;
} APPLE_LID_ANGLE_STATE_OUT, *PAPPLE_LID_ANGLE_STATE_OUT;

#endif /* NTASI_APPLE_LID_ANGLE_IOCTL_H */
