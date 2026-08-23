/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioSep.c — the real backend: Touch ID through the Secure Enclave.
 *
 * This is where the WBDI driver meets the touchid tree. The mapping is
 * deliberately thin, because the interesting work all lives on one side or the
 * other:
 *
 *   mesa_bio_backend_t          touchid
 *   ------------------          -------
 *   init                        sep_boot() + endpoint discovery + sbio_init()
 *                               + xart_init()/xart_restore_all()
 *   status                      cached; catacomb state sampled at init
 *   begin_capture(VERIFY)       sbio_match()
 *   begin_capture(ENROLL)       sbio_enroll_start() / sbio_enroll_capture()
 *   commit_slot                 sbio_enroll_finish()
 *   delete_slot                 sbio_remove_template()   [SBIO 0x57]
 *   list_slots                  sbio_get_identities_list() [SBIO 0x6e]
 *   cancel                      sbio_cancel()
 *
 * What works and what does not, honestly:
 *
 *   • The SBIO opcodes are no longer unknown. sep_proto.h now carries them from
 *     static RE of AppleMesaSEPDriver, so the management operations above are
 *     real calls with real opcodes, not placeholders.
 *
 *   • enroll/match still return -ENOSYS from the touchid core, because those go
 *     through the SEP-driven SPI sensor path (sio_transport), not a direct SBIO
 *     mailbox TYPE. The core says so in sbio_client.h and this file does not
 *     paper over it: an -ENOSYS surfaces as MESA_BIO_VERDICT_ERROR with a
 *     distinct log line, never as a no-match, because "we cannot ask" and "the
 *     finger did not match" are different facts and only one of them should
 *     ever reach a user as a rejection.
 *
 *   • dart-sep is the live gate. Without a translation the SEP can use, nothing
 *     here runs at all — see AppleMesaBioPlat.h.
 */

#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP

#include "AppleMesaBioSep.h"

#include "sep_proto.h"
#include "touchid_compat.h"

#define MESA_SEP_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleMesaBioSep: " _format, __VA_ARGS__))

/* How long a match/enroll capture may stay outstanding before we fail it. The
 * enclave is not obliged to answer a capture nobody is touching. */
#define MESA_SEP_CAPTURE_TIMEOUT_MS 60000u

static mesa_bio_sep_t *mesa_sep_of(void *self)
{
    return (mesa_bio_sep_t *)self;
}

static void mesa_sep_fail_capture(mesa_bio_sep_t *s, mesa_bio_verdict_t verdict)
{
    mesa_bio_result_t r;

    if (!s->armed)
        return;
    s->armed = 0;
    if (s->state == MESA_BIO_SENSOR_BUSY)
        s->state = MESA_BIO_SENSOR_READY;

    memset(&r, 0, sizeof(r));
    s->sequence++;
    r.sequence      = s->sequence;
    r.verdict       = verdict;
    r.slot          = MESA_BIO_SLOT_NONE;
    r.faction       = s->active_faction;
    r.captures_left = MESA_BIO_CAPTURES_UNKNOWN;
    s->base.host->complete(s->base.host_ctx, &r);
}

/* ------------------------------------------------------------------ */
/* SBIO events -> capture verdicts                                     */
/* ------------------------------------------------------------------ */

static void mesa_sep_event(void *ctx, sbio_event_t ev, const void *payload, size_t len)
{
    mesa_bio_sep_t   *s = (mesa_bio_sep_t *)ctx;
    mesa_bio_result_t r;

    switch (ev) {
    case SBIO_EVT_FINGER_ON:
    case SBIO_EVT_FINGER_OFF:
        /*
         * Presence, not outcome: the SEP owns the sensor and reports the verdict
         * separately, so completing a capture here would answer before it had
         * decided. Forward it as presence instead, which is exactly what
         * IOCTL_BIOMETRIC_NOTIFY_WAKE wants.
         */
        if (s->base.host->presence != NULL)
            s->base.host->presence(s->base.host_ctx,
                                   ev == SBIO_EVT_FINGER_ON ? 1 : 0);
        return;

    case SBIO_EVT_ERROR:
        MESA_SEP_LOG(DPFLTR_ERROR_LEVEL, "SBIO error event\n");
        mesa_sep_fail_capture(s, MESA_BIO_VERDICT_ERROR);
        return;

    case SBIO_EVT_MATCH_RESULT:
    case SBIO_EVT_ENROLL_RESULT:
    case SBIO_EVT_CAPTURE_DONE:
    default:
        break;
    }

    if (!s->armed)
        return;
    s->armed = 0;
    if (s->state == MESA_BIO_SENSOR_BUSY)
        s->state = MESA_BIO_SENSOR_READY;

    memset(&r, 0, sizeof(r));
    s->sequence++;
    r.sequence      = s->sequence;
    r.faction       = s->active_faction;
    r.slot          = MESA_BIO_SLOT_NONE;
    r.captures_left = MESA_BIO_CAPTURES_UNKNOWN;

    /*
     * TODO_RE(live): decode the match_result_v2 payload the SEP writes into the
     * OOL-out buffer. sbio_client.h documents that `payload` points at it, but
     * its field offsets are the one thing static RE could not settle — they come
     * out of a BaseASCTracer capture of EP 0x08, not out of the kext's symbol
     * table.
     *
     * Until then the only correct thing to report is that we cannot tell. This
     * deliberately does NOT guess a slot number: a wrong slot is an unlock as
     * the wrong user, which is worse than no unlock at all.
     */
    if (payload == NULL || len == 0) {
        r.verdict = MESA_BIO_VERDICT_ERROR;
    } else {
        MESA_SEP_LOG(DPFLTR_WARNING_LEVEL,
                     "SBIO result payload (%Iu bytes) not decodable yet "
                     "(match_result_v2 offsets are TODO_RE(live))\n", len);
        r.verdict = MESA_BIO_VERDICT_ERROR;
    }

    s->base.host->complete(s->base.host_ctx, &r);
}

void mesa_bio_sep_pump(mesa_bio_sep_t *s)
{
    sep_msg_t m;

    if (s == NULL || !s->booted)
        return;

    sep_pump(&s->plat->Sep);
    while (sep_rx_take(&s->plat->Sep, SEP_EP_SBIO, &m) == 0)
        (void)sbio_handle_msg(&s->sbio, m);
}

/* ------------------------------------------------------------------ */
/* backend ops                                                         */
/* ------------------------------------------------------------------ */

static int mesa_sep_init(void *self, const mesa_bio_host_ops_t *host, void *host_ctx)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);
    int             rc;

    if (host == NULL || host->complete == NULL)
        return MESA_BIO_EINVAL;

    s->base.host     = host;
    s->base.host_ctx = host_ctx;

    if (s->plat == NULL || !MesaPlatIsUsable(s->plat)) {
        MESA_SEP_LOG(DPFLTR_ERROR_LEVEL,
                     "platform not usable (no mailbox MMIO, or dart-sep mode is "
                     "None); not attempting to boot the SEP\n");
        s->state = MESA_BIO_SENSOR_FAILURE;
        return MESA_BIO_EINVAL;
    }

    /*
     * Gate 1: bring SEPOS up. On macOS iBoot has already done this and the SEP
     * is running by the time any driver looks; on a custom OS it is asleep, so
     * this is the step Asahi does not perform and without which no endpoint
     * answers.
     */
    rc = sep_boot(&s->plat->Sep);
    if (rc != 0) {
        MESA_SEP_LOG(DPFLTR_ERROR_LEVEL, "sep_boot failed: %d\n", rc);
        s->state = MESA_BIO_SENSOR_FAILURE;
        return MESA_BIO_EINVAL;
    }
    s->booted = 1;

    /*
     * Discovery must actually have advertised the biometric endpoint. Asking
     * whether SBIO answered is the difference between "SEPOS booted" and "SEPOS
     * booted with a biometric app", and a SEP without the latter will simply
     * ignore every transact we send.
     */
    if (!s->plat->Sep.ep_known[SEP_EP_SBIO]) {
        MESA_SEP_LOG(DPFLTR_ERROR_LEVEL,
                     "SEPOS booted but endpoint 0x08 (SBIO) never advertised\n");
        s->state = MESA_BIO_SENSOR_FAILURE;
        return MESA_BIO_EINVAL;
    }

    rc = sbio_init(&s->sbio, &s->plat->Sep, mesa_sep_event, s);
    if (rc != 0) {
        MESA_SEP_LOG(DPFLTR_ERROR_LEVEL, "sbio_init failed: %d\n", rc);
        s->state = MESA_BIO_SENSOR_FAILURE;
        return MESA_BIO_EINVAL;
    }
    s->sbio_ready = 1;

    /*
     * xART. This is what makes an enrollment outlive a reboot: SEPOS hands the
     * AP wrapped anti-replay blobs and expects the exact bytes back next boot.
     * A failure here is not fatal to matching in this session, so it is logged
     * and carried rather than failing the start — but enrollments will not
     * survive, and that is worth saying out loud.
     */
    {
        uint8_t os_uuid[16];

        if (tp_rand(os_uuid, sizeof(os_uuid)) == 0 &&
            xart_init(&s->xart, &s->plat->Sep, os_uuid) == 0) {
            if (xart_restore_all(&s->xart) == 0) {
                s->xart_ready = 1;
            } else {
                MESA_SEP_LOG(DPFLTR_WARNING_LEVEL,
                             "xART restore failed; enrollments will not survive "
                             "a reboot\n");
            }
        }
    }

    s->state = MESA_BIO_SENSOR_READY;
    MESA_SEP_LOG(DPFLTR_INFO_LEVEL, "SEP backend up (SBIO ready, xART %s)\n",
                 s->xart_ready ? "ready" : "unavailable");
    return MESA_BIO_OK;
}

static void mesa_sep_release(void *self)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    if (s->armed && s->sbio_ready)
        (void)sbio_cancel(&s->sbio);
    s->armed = 0;
    s->state = MESA_BIO_SENSOR_FAILURE;
}

static int mesa_sep_reset(void *self)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;

    (void)sbio_cancel(&s->sbio);
    s->armed         = 0;
    s->enroll_active = 0;
    s->enroll_slot   = MESA_BIO_SLOT_NONE;
    s->state         = MESA_BIO_SENSOR_READY;
    return MESA_BIO_OK;
}

static int mesa_sep_status(void *self, mesa_bio_sensor_state_t *out)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    if (out == NULL)
        return MESA_BIO_EINVAL;

    /*
     * Cached rather than queried. A status read is a full GenericTransfer
     * round-trip to the enclave, and WbioSrvc polls this; turning every poll
     * into SEP traffic would be a self-inflicted denial of service on the very
     * mailbox the capture needs.
     */
    *out = s->state;
    return MESA_BIO_OK;
}

static int mesa_sep_begin_capture(void *self, mesa_bio_purpose_t purpose,
                             uint8_t faction, uint8_t slot)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);
    int             rc;

    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;
    if (s->armed)
        return MESA_BIO_EBUSY;
    if (s->state == MESA_BIO_SENSOR_LOCKED_OUT && purpose != MESA_BIO_PURPOSE_ENROLL)
        return MESA_BIO_EBUSY;

    s->active_faction = faction;
    s->purpose        = purpose;
    s->armed          = 1;
    s->state          = MESA_BIO_SENSOR_BUSY;

    if (purpose == MESA_BIO_PURPOSE_ENROLL) {
        if (!s->enroll_active || s->enroll_slot != slot) {
            s->enroll_slot   = slot;
            s->enroll_active = 1;
            rc = sbio_enroll_start(&s->sbio, (sbio_faction_t)faction, slot);
        } else {
            /* The AP holds no fingerprint pixels — the sensor's SPI link is
             * paired to the SEP — so the capture call carries no frame and the
             * SEP sources the touch itself. */
            rc = sbio_enroll_capture(&s->sbio, NULL, 0);
        }
    } else {
        rc = sbio_match(&s->sbio, (sbio_faction_t)faction);
    }

    if (rc != 0) {
        s->armed = 0;
        s->state = MESA_BIO_SENSOR_READY;
        if (rc == -ENOSYS) {
            /* Not a defect in this file: the sensor path (sio_transport) is not
             * wired to a live sensor yet. Distinct log, distinct error — never a
             * no-match. */
            MESA_SEP_LOG(DPFLTR_WARNING_LEVEL,
                         "capture purpose %u needs the SIO sensor path, which is "
                         "not live (touchid sbio_client returns ENOSYS)\n",
                         (unsigned)purpose);
        } else {
            MESA_SEP_LOG(DPFLTR_ERROR_LEVEL, "capture start failed: %d\n", rc);
        }
        return MESA_BIO_EINVAL;
    }

    return s->base.host->arm_timer(s->base.host_ctx, MESA_SEP_CAPTURE_TIMEOUT_MS);
}

static int mesa_sep_cancel(void *self)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    if (!s->armed)
        return MESA_BIO_OK;
    s->armed = 0;
    s->state = MESA_BIO_SENSOR_READY;
    if (s->base.host->cancel_timer != NULL)
        s->base.host->cancel_timer(s->base.host_ctx);
    return sbio_cancel(&s->sbio) == 0 ? MESA_BIO_OK : MESA_BIO_EINVAL;
}

static int mesa_sep_indicator(void *self, int on)
{
    UNREFERENCED_PARAMETER(self);
    UNREFERENCED_PARAMETER(on);
    return MESA_BIO_OK;   /* Touch ID has no driver-controlled indicator */
}

/*
 * Finger-detect. macOS drives this with BM_OP_FINGER_DETECT_MODE (0x26) and
 * BM_OP_ENABLE_BACKGROUND_FDET (0x69), both of which sep_proto.h classifies as
 * sensor-path commands — they go to the sensor over SIO, not to the SEP over
 * the SBIO mailbox. So presence has the same gate enroll and match have, and
 * says so rather than silently succeeding and never reporting a touch.
 */
static int mesa_sep_set_presence(void *self, int enable)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    UNREFERENCED_PARAMETER(enable);   /* used only by the free-build log */

    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;

    MESA_SEP_LOG(DPFLTR_WARNING_LEVEL,
                 "finger-detect %s needs the SIO sensor path, which is not live\n",
                 enable ? "arm" : "disarm");
    return MESA_BIO_ENOENT;
}

/* macOS BM_OP_REMOVE_USER_DATA (0x48) -> SBIO 0x3c. One enclave operation. */
static int mesa_sep_delete_all(void *self, uint8_t faction)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;

    return sbio_remove_user_data(&s->sbio, (sbio_faction_t)faction) == 0
               ? MESA_BIO_OK : MESA_BIO_EINVAL;
}

static int mesa_sep_commit_slot(void *self, uint8_t faction, uint8_t slot)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);
    int             rc;

    UNREFERENCED_PARAMETER(faction);
    UNREFERENCED_PARAMETER(slot);

    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;

    rc = sbio_enroll_finish(&s->sbio);
    s->enroll_slot   = MESA_BIO_SLOT_NONE;
    s->enroll_active = 0;
    if (rc != 0)
        return MESA_BIO_EINVAL;

    /*
     * Push the enclave's new anti-replay state to storage immediately. Deferring
     * it to shutdown would mean a crash between enrolling and rebooting loses a
     * template the user watched succeed.
     */
    if (s->xart_ready) {
        xart_blob_t blob;
        size_t      len = 0;
        char        uuid_str[37];

        if (xart_fetch(&s->xart, &blob, sizeof(blob), &len, uuid_str) == 0)
            (void)xart_persist(&s->xart, &blob, len);
    }
    return MESA_BIO_OK;
}

static int mesa_sep_delete_slot(void *self, uint8_t faction, uint8_t slot)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;

    return sbio_remove_template(&s->sbio, (sbio_faction_t)faction, slot) == 0
               ? MESA_BIO_OK : MESA_BIO_EINVAL;
}

static int mesa_sep_list_slots(void *self, uint8_t faction, uint8_t *out, size_t *count)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);
    uint8_t         records[512];
    size_t          n = 0;
    int             rc;

    UNREFERENCED_PARAMETER(faction);

    if (out == NULL || count == NULL)
        return MESA_BIO_EINVAL;
    if (!s->sbio_ready)
        return MESA_BIO_EINVAL;

    rc = sbio_get_identities_list(&s->sbio, records, sizeof(records), &n);
    if (rc != 0)
        return MESA_BIO_EINVAL;

    /*
     * TODO_RE(live). The transact succeeds and the enclave writes its identity
     * list into the OOL-out buffer, but the record layout — stride, where the
     * finger id sits, how factions are delimited — is not in the kext's symbols;
     * it needs one traced enumeration to settle.
     *
     * Returning ENOSYS rather than a guessed parse is deliberate. This list is
     * what the driver's index is reconciled against, so a wrong stride would
     * silently re-point Windows identities at the wrong enclave templates, which
     * is exactly the mis-attribution the whole index design exists to prevent.
     */
    MESA_SEP_LOG(DPFLTR_WARNING_LEVEL,
                 "identities list returned %Iu bytes; record layout is "
                 "TODO_RE(live), not parsing\n", n);
    *count = 0;
    return MESA_BIO_ENOENT;
}

static void mesa_sep_tick(void *self)
{
    mesa_bio_sep_t *s = mesa_sep_of(self);

    /* Drain first: the answer may already be sitting in the mailbox, in which
     * case this is a completion, not a timeout. */
    mesa_bio_sep_pump(s);

    if (!s->armed)
        return;

    MESA_SEP_LOG(DPFLTR_WARNING_LEVEL, "capture timed out with no SBIO reply\n");
    (void)sbio_cancel(&s->sbio);
    mesa_sep_fail_capture(s, MESA_BIO_VERDICT_ERROR);
}

static const mesa_bio_backend_ops_t g_sep_ops = {
    "sep",
    mesa_sep_init,
    mesa_sep_release,
    mesa_sep_reset,
    mesa_sep_status,
    mesa_sep_begin_capture,
    mesa_sep_cancel,
    mesa_sep_indicator,
    mesa_sep_set_presence,
    mesa_sep_commit_slot,
    mesa_sep_delete_slot,
    mesa_sep_delete_all,
    mesa_sep_list_slots,
    mesa_sep_tick
};

mesa_bio_backend_t *mesa_bio_sep_construct(mesa_bio_sep_t *s, PMESA_PLAT plat)
{
    if (s == NULL)
        return NULL;

    memset(s, 0, sizeof(*s));
    s->base.ops    = &g_sep_ops;
    s->plat        = plat;
    s->state       = MESA_BIO_SENSOR_NOT_CALIBRATED;
    s->enroll_slot = MESA_BIO_SLOT_NONE;
    return &s->base;
}

#endif /* MESA_BIO_ENABLE_SEP */
