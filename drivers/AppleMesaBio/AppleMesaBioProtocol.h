/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioProtocol.h — the private contract between AppleMesaBio.sys and
 * the three WinBio adapter DLLs in adapters/.
 *
 * WBDI's standard IOCTLs cover capture, status, reset and indicator. Everything
 * an ADVANCED-mode sensor additionally needs — reserving a SEP slot, walking the
 * {SID, finger} -> {faction, slot} index, driving an enrollment session — has no
 * standard IOCTL, so it rides the vendor channel below.
 *
 * Note there is no "IOCTL_BIOMETRIC_CONTROL_UNIT" in winbio_ioctl.h, despite the
 * adapter interfaces having ControlUnit/ControlUnitPrivileged entry points: the
 * WBDI side of that pair is IOCTL_BIOMETRIC_VENDOR, function 0x800, and how a
 * vendor separates privileged traffic is left to the vendor. We take the next
 * function code and give it FILE_WRITE_ACCESS, so the privilege distinction is
 * enforced by the I/O manager against the handle's access rather than by a flag
 * the caller sets.
 *
 * Portable C: included by the kernel driver and by the user-mode adapter DLLs.
 * Layouts are fixed-width and explicitly padded so a 32-bit caller (there is
 * none today, but WOW64 exists) cannot skew them.
 */
#ifndef APPLE_MESA_BIO_PROTOCOL_H
#define APPLE_MESA_BIO_PROTOCOL_H

#include "AppleMesaBioCore.h"

/* ------------------------------------------------------------------ */
/* transport                                                           */
/* ------------------------------------------------------------------ */

/*
 * Spelled out rather than via CTL_CODE so this header stays includable from
 * both the kernel driver and the user-mode adapters without dragging in
 * ntddk.h or winioctl.h. AppleMesaBio.c C_ASSERTs the first against the real
 * IOCTL_BIOMETRIC_VENDOR.
 *
 *   FILE_DEVICE_BIOMETRIC = 0x44, METHOD_BUFFERED = 0, FILE_WRITE_ACCESS = 2
 */
#define MESA_BIO_CTL_CODE(func, access) \
    ((0x00000044u << 16) | ((uint32_t)(access) << 14) | ((uint32_t)(func) << 2))

#define IOCTL_MESA_BIO_VENDOR             MESA_BIO_CTL_CODE(0x800u, 0u)
#define IOCTL_MESA_BIO_VENDOR_PRIVILEGED  MESA_BIO_CTL_CODE(0x801u, 2u)

/*
 * WBDI payload geometry, pinned from both sides.
 *
 * The driver cannot include the SDK's winbio headers (they are user mode) and
 * the adapters cannot include the driver's transcription of them (it is kernel
 * mode), so neither can check itself against the other directly. These literals
 * are the shared referent: AppleMesaBio.h asserts the transcribed structs match
 * them, adapters/AppleMesaBioAdapter.h asserts the SDK's structs match them. Get
 * one wrong and a build fails; get the transcription wrong and the *other* build
 * fails. Nothing reaches a machine mismatched.
 */
#define MESA_WBDI_SIZEOF_SENSOR_ATTRIBUTES   1580u
#define MESA_WBDI_SIZEOF_CAPTURE_DATA          24u
#define MESA_WBDI_SIZEOF_CAPTURE_PARAMETERS    32u
#define MESA_WBDI_SIZEOF_DIAGNOSTICS           20u
#define MESA_WBDI_OFFSET_CAPTURE_DATA_BYTES    20u
#define MESA_WBDI_SIZEOF_NOTIFY_WAKE           12u

/* ------------------------------------------------------------------ */
/* control-unit operation codes                                        */
/* ------------------------------------------------------------------ */

#define MESA_BIO_CTRL_GET_INFO        0x1000u
#define MESA_BIO_CTRL_INDEX_ENUM      0x1001u
#define MESA_BIO_CTRL_INDEX_REMOVE    0x1003u
#define MESA_BIO_CTRL_INDEX_CLEAR     0x1004u
#define MESA_BIO_CTRL_ENROLL_BEGIN    0x1010u
#define MESA_BIO_CTRL_ENROLL_STATUS   0x1011u
#define MESA_BIO_CTRL_ENROLL_COMMIT   0x1012u
#define MESA_BIO_CTRL_ENROLL_DISCARD  0x1013u
#define MESA_BIO_CTRL_INDEX_REMOVE_SID 0x1005u  /* every finger of one user  */
#define MESA_BIO_CTRL_SET_MODE        0x1020u
#define MESA_BIO_CTRL_SET_PRESENCE    0x1030u  /* arm/disarm finger-detect   */

/* Privileged: inject a simulated touch outcome. Rejected outright by the SEP
 * backend — it exists so the stub can drive the WinBio state machine through
 * match / no-match / retry / lockout without a finger. */
#define MESA_BIO_CTRL_SIM_FINGER      0x1F00u
/* Privileged: put the simulated finger on or off the sensor, so the wake path
 * can be driven without hardware. Stub backend only. */
#define MESA_BIO_CTRL_SIM_PRESENCE    0x1F01u

/* Protocol revision, returned by GET_INFO. The adapters refuse to attach to a
 * driver whose revision they do not know, which is the failure mode you want
 * when a .sys and a .dll drift out of step in the artifacts directory. */
#define MESA_BIO_PROTOCOL_REVISION    1u

/* Sensor modes, mirroring WINBIO_SENSOR_*_MODE. BASIC is refused: the AP cannot
 * see fingerprint frames on this hardware at all (the sensor's SPI link is
 * factory-paired AES-CCM to the SEP), so a basic-mode pipeline could never be
 * fed. Reporting that as an explicit refusal beats returning empty samples. */
#define MESA_BIO_MODE_BASIC           1u
#define MESA_BIO_MODE_ADVANCED        2u

/* ------------------------------------------------------------------ */
/* payloads                                                            */
/* ------------------------------------------------------------------ */

/*
 * Every control-unit request starts with this header, followed by the op's own
 * payload, in the IOCTL's input buffer.
 *
 * This is our layout rather than the WDK's WINBIO_CONTROL_UNIT_PARAMETERS
 * because nothing else ever builds these requests: an application's
 * WinBioControlUnit() call lands in the *adapter*, which then decides what to
 * send down. Driver and adapters are built together from this header, so the
 * contract is closed.
 */
typedef struct mesa_bio_ctrl_hdr {
    uint32_t control_code;   /* MESA_BIO_CTRL_*  */
    uint32_t payload_size;   /* bytes following this header */
} mesa_bio_ctrl_hdr_t;

typedef struct mesa_bio_info {
    uint32_t revision;          /* MESA_BIO_PROTOCOL_REVISION            */
    uint32_t backend_is_sep;    /* 0 = stub (no hardware), 1 = SEP        */
    uint32_t max_slots;         /* MESA_BIO_MAX_SLOTS                     */
    uint32_t enrolled;          /* live index records                     */
    uint32_t generation;        /* index generation counter               */
    uint32_t sensor_state;      /* mesa_bio_sensor_state_t                */
    uint32_t mode;              /* MESA_BIO_MODE_*                        */
    uint32_t presence_capable;  /* backend can report finger-detect        */
    uint32_t presence_armed;
    uint32_t reserved;
} mesa_bio_info_t;

/* Identity as the adapters see it: the raw bytes of a WINBIO_IDENTITY of type
 * WINBIO_ID_TYPE_SID, plus the ANSI-381 finger position. Passing the SID bytes
 * rather than a WINBIO_IDENTITY keeps the kernel out of winbio_types.h. */
typedef struct mesa_bio_identity {
    uint8_t  sid[MESA_BIO_MAX_SID_BYTES];
    uint32_t sid_len;
    uint32_t subfactor;
} mesa_bio_identity_t;

/*
 * ENROLL_BEGIN carries no identity — see mesa_bio_enroll_begin(). The identity
 * arrives with ENROLL_COMMIT, which is the first moment WinBio knows it.
 */
typedef struct mesa_bio_enroll_req {
    uint32_t faction;
    uint32_t required;   /* 0 = driver default */
} mesa_bio_enroll_req_t;

typedef struct mesa_bio_enroll_commit_req {
    mesa_bio_identity_t id;
} mesa_bio_enroll_commit_req_t;

typedef struct mesa_bio_enroll_rsp {
    uint32_t state;        /* mesa_bio_enroll_state_t        */
    uint32_t slot;         /* reserved SEP slot              */
    uint32_t accepted;
    uint32_t required;
    uint32_t last_reject;  /* MESA_BIO_REJECT_*              */
    uint32_t reserved;
} mesa_bio_enroll_rsp_t;

typedef struct mesa_bio_index_entry {
    mesa_bio_identity_t id;
    uint32_t            faction;
    uint32_t            slot;
} mesa_bio_index_entry_t;

/* INDEX_ENUM: send a start cursor, receive up to `count` entries plus the
 * cursor to resume from. WinBio's FirstRecord/NextRecord walk maps onto this. */
typedef struct mesa_bio_index_enum_req {
    uint32_t cursor;
    uint32_t max_entries;
} mesa_bio_index_enum_req_t;

typedef struct mesa_bio_index_enum_rsp {
    uint32_t               cursor;      /* resume value; 0 when exhausted */
    uint32_t               count;
    mesa_bio_index_entry_t entries[MESA_BIO_MAX_RECORDS];
} mesa_bio_index_enum_rsp_t;

/* Payload for SET_PRESENCE and SIM_PRESENCE alike. */
typedef struct mesa_bio_flag_req {
    uint32_t value;
    uint32_t reserved;
} mesa_bio_flag_req_t;

typedef struct mesa_bio_sim_req {
    uint32_t verdict;        /* mesa_bio_verdict_t   */
    uint32_t faction;
    uint32_t slot;           /* MESA_BIO_SLOT_NONE for "stranger"  */
    uint32_t reject_detail;
    uint32_t latency_ms;     /* 0 = leave unchanged  */
    uint32_t reserved;
} mesa_bio_sim_req_t;

#endif /* APPLE_MESA_BIO_PROTOCOL_H */
