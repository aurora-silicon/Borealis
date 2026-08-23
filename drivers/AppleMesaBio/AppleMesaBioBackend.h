/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioBackend.h — the seam the SEP plugs into.
 *
 * The WBDI driver never talks to hardware directly. It talks to a backend that
 * answers exactly one question — "did a finger touch, and whose was it?" — and
 * two implementations exist:
 *
 *   AppleMesaBioStub.c   portable, no hardware. Simulates touches on a timer or
 *                        on demand, so the whole Windows Hello path (enroll in
 *                        Settings, unlock at logon, WebAuthn) can be brought up
 *                        and regression-tested before any SEP work lands.
 *
 *   AppleMesaBioSep.c    the real one: sep_boot() + GenericTransfer + SBIO on
 *                        endpoint 0x08, over the touchid/ core. Built when
 *                        MESA_BIO_ENABLE_SEP=1. Not the default because it can
 *                        only reach the enclave once dart-sep gives it a
 *                        translation — see AppleMesaBioPlat.h.
 *
 * The interface is deliberately portable C — no NTSTATUS, no WDF — for the same
 * reason ../../../touchid/include/touchid_plat.h is: it keeps the stub backend
 * host-testable and keeps every OS assumption on the driver side of the seam.
 *
 * Threading contract: begin_capture() arms and returns immediately. Exactly one
 * host->complete() call follows per armed capture, unless cancel() wins the
 * race, in which case none does. The driver serialises: it never has two
 * captures in flight, so backends need no internal queue.
 */
#ifndef APPLE_MESA_BIO_BACKEND_H
#define APPLE_MESA_BIO_BACKEND_H

#include "AppleMesaBioCore.h"

/* Why the capture was requested. Maps from WINBIO_BIR_PURPOSE; the SEP cares
 * because enrollment and verification are different SBIO operations, not two
 * readings of one operation. */
typedef enum {
    MESA_BIO_PURPOSE_VERIFY = 0,   /* is this the identity we expect?    */
    MESA_BIO_PURPOSE_IDENTIFY,     /* which enrolled finger is this?     */
    MESA_BIO_PURPOSE_ENROLL        /* feed one sub-capture into a slot   */
} mesa_bio_purpose_t;

/* Mirrors the WINBIO_SENSOR_STATUS set the driver reports through
 * IOCTL_BIOMETRIC_GET_SENSOR_STATUS. */
typedef enum {
    MESA_BIO_SENSOR_READY = 0,
    MESA_BIO_SENSOR_BUSY,
    MESA_BIO_SENSOR_NOT_CALIBRATED,
    MESA_BIO_SENSOR_FAILURE,
    MESA_BIO_SENSOR_LOCKED_OUT      /* SEP lockout: password required     */
} mesa_bio_sensor_state_t;

/* ------------------------------------------------------------------ */
/* services the driver offers a backend                                */
/* ------------------------------------------------------------------ */

typedef struct mesa_bio_host_ops {
    /*
     * One armed capture finished. Called from whatever context the backend
     * runs in — for the SEP backend that is the mailbox DPC, so the driver's
     * implementation must be DISPATCH_LEVEL-safe (it completes a pended WDF
     * request and does nothing else).
     */
    void (*complete)(void *host, const mesa_bio_result_t *result);

    /*
     * Schedule tick() after `ms`. The stub backend uses this to fake a finger
     * landing; the SEP backend uses it only for the SBIO response watchdog.
     * Returns MESA_BIO_OK or a negative mesa_bio_status_t.
     */
    int (*arm_timer)(void *host, uint32_t ms);
    void (*cancel_timer)(void *host);

    /*
     * A finger arrived on the sensor with no capture outstanding.
     *
     * This is a different event from complete(), not a variant of it, and the
     * distinction is the whole point of presence support: complete() answers a
     * question WinBio asked, presence() reports something the hardware noticed
     * on its own. It carries no verdict and no identity — the sensor knows a
     * finger is there, not whose it is — so nothing downstream may treat it as
     * an authentication result.
     */
    void (*presence)(void *host, int finger_on);

    /* Printf-style trace; the driver routes it to KdPrintEx. */
    void (*log)(void *host, const char *msg);
} mesa_bio_host_ops_t;

/* ------------------------------------------------------------------ */
/* the backend itself                                                  */
/* ------------------------------------------------------------------ */

typedef struct mesa_bio_backend_ops {
    const char *name;

    int  (*init)(void *self, const mesa_bio_host_ops_t *host, void *host_ctx);
    void (*release)(void *self);

    /* IOCTL_BIOMETRIC_RESET / _GET_SENSOR_STATUS */
    int  (*reset)(void *self);
    int  (*status)(void *self, mesa_bio_sensor_state_t *out);

    /* IOCTL_BIOMETRIC_CAPTURE_DATA. `faction`/`slot` are meaningful for
     * ENROLL (which slot to build) and ignored otherwise. */
    int  (*begin_capture)(void *self, mesa_bio_purpose_t purpose,
                          uint8_t faction, uint8_t slot);
    int  (*cancel)(void *self);

    /* IOCTL_BIOMETRIC_SET_INDICATOR. Touch ID has no indicator LED of its own
     * (the ring is a Mac-model-specific thing), so this is a no-op on both
     * backends today — kept because WBDI requires the IOCTL to succeed. */
    int  (*indicator)(void *self, int on);

    /*
     * Arm or disarm finger-detect. While armed the backend reports touches
     * through host->presence() without any capture being outstanding; this is
     * what backs IOCTL_BIOMETRIC_NOTIFY_WAKE and, on macOS, is
     * BM_OP_FINGER_DETECT_MODE (0x26) / BM_OP_ENABLE_BACKGROUND_FDET (0x69).
     *
     * Optional: a backend that cannot detect presence leaves this NULL and the
     * driver reports the sensor as lacking WINBIO_CAPABILITY_WAKE, rather than
     * claiming a capability it would then never deliver on.
     */
    int  (*set_presence)(void *self, int enable);

    /* Enclave-side template lifecycle. The index in AppleMesaBioCore.c is the
     * Windows-side mirror; these are the authoritative operations. */
    int  (*commit_slot)(void *self, uint8_t faction, uint8_t slot);
    int  (*delete_slot)(void *self, uint8_t faction, uint8_t slot);
    /*
     * Drop every template in a faction in one enclave operation — macOS
     * BM_OP_REMOVE_USER_DATA. Not a loop over delete_slot: a loop that fails
     * halfway leaves a user with some fingerprints still enrolled and no record
     * saying which.
     */
    int  (*delete_all)(void *self, uint8_t faction);
    int  (*list_slots)(void *self, uint8_t faction, uint8_t *out, size_t *count);

    /* Fired by the driver when the host timer expires. */
    void (*tick)(void *self);
} mesa_bio_backend_ops_t;

/*
 * A backend instance. Concrete backends embed this as their first member so a
 * pointer to the instance is a pointer to the header.
 */
typedef struct mesa_bio_backend {
    const mesa_bio_backend_ops_t *ops;
    const mesa_bio_host_ops_t    *host;
    void                         *host_ctx;
} mesa_bio_backend_t;

/* ------------------------------------------------------------------ */
/* stub backend (portable; built on the host by the core tests)        */
/* ------------------------------------------------------------------ */

/*
 * The stub models a sensor that always sees the finger configured by
 * mesa_bio_stub_set_finger(). Defaults: slot 0, faction 0, verdict MATCH,
 * latency 250 ms. Set slot to MESA_BIO_SLOT_NONE to simulate a stranger's
 * finger (verdict NO_MATCH), or the verdict to RETRY/LOCKOUT to exercise the
 * WinBio reject and lockout paths without a SEP.
 */
typedef struct mesa_bio_stub {
    mesa_bio_backend_t      base;
    mesa_bio_sensor_state_t state;
    int                     armed;
    mesa_bio_purpose_t      purpose;
    uint8_t                 enroll_faction;
    uint8_t                 enroll_slot;
    uint32_t                sequence;

    /* presence / finger-detect */
    int                     presence_armed;
    int                     finger_on;

    /* simulated finger */
    mesa_bio_verdict_t      sim_verdict;
    uint8_t                 sim_slot;
    uint8_t                 sim_faction;
    uint8_t                 sim_reject;
    uint32_t                sim_latency_ms;
    uint32_t                sim_enroll_touches;   /* touches to complete enroll */
    uint32_t                enroll_progress;

    /* enclave-side slot occupancy, so list/delete behave like a real SEP */
    uint8_t                 slot_used[MESA_BIO_MAX_SLOTS];
} mesa_bio_stub_t;

void mesa_bio_stub_construct(mesa_bio_stub_t *s);
void mesa_bio_stub_set_finger(mesa_bio_stub_t *s, mesa_bio_verdict_t verdict,
                              uint8_t faction, uint8_t slot, uint8_t reject);
void mesa_bio_stub_set_latency(mesa_bio_stub_t *s, uint32_t ms);

/*
 * Drive the simulated finger on and off the sensor. With presence armed this
 * fires host->presence(); with a capture outstanding the tick that follows
 * resolves it. Lets the whole wake path be exercised with no hardware.
 */
void mesa_bio_stub_set_finger_on(mesa_bio_stub_t *s, int finger_on);

/* ------------------------------------------------------------------ */
/* SEP backend                                                         */
/* ------------------------------------------------------------------ */

/*
 * The SEP backend's instance type and constructor live in AppleMesaBioSep.h,
 * not here: it embeds sbio_client_t and xart_client_t, so declaring it would
 * drag the touchid core onto the include path of every stub-only build.
 */

#endif /* APPLE_MESA_BIO_BACKEND_H */
