/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioSep.h — instance state for the SEP backend.
 *
 * Split out from AppleMesaBioBackend.h so the stub-only build (the default)
 * never includes the touchid core and therefore needs none of it on the include
 * path.
 */
#ifndef APPLE_MESA_BIO_SEP_H
#define APPLE_MESA_BIO_SEP_H

#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP

#include "AppleMesaBioBackend.h"
#include "AppleMesaBioPlat.h"

#include "sbio_client.h"      /* touchid/sbio */
#include "xart_client.h"      /* touchid/xart */

typedef struct mesa_bio_sep {
    mesa_bio_backend_t      base;

    PMESA_PLAT              plat;       /* owns sep_dev_t; not ours to free */
    sbio_client_t           sbio;
    xart_client_t           xart;

    mesa_bio_sensor_state_t state;
    int                     booted;         /* sep_boot() reached SEPOS      */
    int                     sbio_ready;     /* EP 0x08 present + OOL bound   */
    int                     xart_ready;

    int                     armed;
    mesa_bio_purpose_t      purpose;
    uint8_t                 active_faction;
    uint8_t                 enroll_slot;
    int                     enroll_active;
    uint32_t                sequence;
} mesa_bio_sep_t;

/*
 * Construct over an already-created platform backend. Does not talk to the SEP;
 * init() does that, because it can fail in ways the caller must see.
 */
mesa_bio_backend_t *mesa_bio_sep_construct(mesa_bio_sep_t *s, PMESA_PLAT plat);

/* Drain the mailbox and dispatch anything for EP 0x08. The driver's timer calls
 * this; an interrupt DPC would call exactly the same thing. */
void mesa_bio_sep_pump(mesa_bio_sep_t *s);

#endif /* MESA_BIO_ENABLE_SEP */
#endif /* APPLE_MESA_BIO_SEP_H */
