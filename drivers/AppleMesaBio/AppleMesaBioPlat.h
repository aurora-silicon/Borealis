/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioPlat.h — the Windows implementation of touchid/include/touchid_plat.h.
 *
 * The touchid tree is OS-agnostic and reaches hardware only through that
 * surface: MMIO, dart-sep mapping, physical reads, the SEPFW/manifest regions,
 * delays, RNG, and non-volatile storage for xART blobs. This is the KMDF side
 * of all of it.
 *
 * One instance only. tp_* takes a `sep_dev_t *`, which the touchid core owns and
 * which carries no back-pointer, so the backend resolves it through a single
 * file-static. That is not a shortcut being paid for later: a Mac has exactly
 * one Secure Enclave, and MesaPlatCreate refuses a second device rather than
 * quietly serving the wrong one.
 */
#ifndef APPLE_MESA_BIO_PLAT_H
#define APPLE_MESA_BIO_PLAT_H

#include <ntddk.h>
#include <wdf.h>

#include "sep_mailbox.h"   /* touchid/sep */

/*
 * How the SEP's IOVA space is reached.
 *
 * The SEP sits behind dart-sep, so every buffer handed to it — the boot
 * shared-memory image, SEPFW, the SBIO OOL buffers — needs an IOVA the SEP can
 * translate. Windows has no dart-sep driver, so there are exactly two honest
 * positions and no third:
 *
 *   NONE      (default) dart-sep state is unknown, so mapping fails and
 *             sep_boot() stops with a diagnosable error. Wrong guesses here do
 *             not produce a wrong pointer, they produce a signed SEPOS reading
 *             unmapped IOVA — the failure mode is a wedged enclave, not a bad
 *             read, which is why this is the default.
 *
 *   IDENTITY  the bootloader left dart-sep translating IOVA == physical (or
 *             bypassing), so a contiguous physical allocation is directly
 *             usable. Correct only if that is actually true, so it must be
 *             asserted deliberately: registry DWORD "DartSepMode" = 1 under the
 *             device's hardware key. Every map logs its physical range so a
 *             trace can confirm the assumption held.
 *
 * A third mode — this driver programming dart-sep's page tables itself — is the
 * real answer and is NEEDS-HARDWARE: it needs the dart-sep register map and
 * TLB-invalidate sequence, which no capture in this tree has yet. The PTE
 * encoding it would use already exists and is tested, in ../AppleDart.
 */
typedef enum _MESA_DART_MODE {
    MesaDartModeNone     = 0,
    MesaDartModeIdentity = 1
} MESA_DART_MODE;

/* Bounded because the SEP's buffer set is known and small: boot shmem, SEPFW,
 * SBIO OOL in/out, and headroom. A leak shows up as a failed map at start, not
 * as unbounded pool growth. */
#define MESA_PLAT_MAX_MAPS 8

typedef struct _MESA_PLAT_MAP {
    PVOID            Va;
    PHYSICAL_ADDRESS Physical;
    SIZE_T           Size;
    BOOLEAN          Owned;      /* we allocated it, so we free it        */
    BOOLEAN          InUse;
} MESA_PLAT_MAP, *PMESA_PLAT_MAP;

typedef struct _MESA_PLAT {
    WDFDEVICE      Device;

    /* Mailbox MMIO — the SEP ASC block. tp_mmio_* offsets are relative to it. */
    PUCHAR         MailboxBase;
    SIZE_T         MailboxLength;

    /* Regions m1n1 staged for the SEPROM. Physical addresses, not mapped. */
    PHYSICAL_ADDRESS SepFwPhysical;   SIZE_T SepFwSize;
    PHYSICAL_ADDRESS LpolPhysical;    SIZE_T LpolSize;
    PHYSICAL_ADDRESS IbotPhysical;    SIZE_T IbotSize;

    MESA_DART_MODE DartMode;
    MESA_PLAT_MAP  Maps[MESA_PLAT_MAX_MAPS];

    /* xART blob store: a subkey of the device's software key. */
    WDFKEY         NvKey;

    /* The touchid core's device object, embedded so its lifetime is ours. */
    sep_dev_t      Sep;
} MESA_PLAT, *PMESA_PLAT;

/*
 * Bring the backend up from the PnP resource list: map MMIO, read the staged
 * firmware regions, open the xART store. Does not touch the SEP.
 */
NTSTATUS MesaPlatCreate(PMESA_PLAT Plat, WDFDEVICE Device,
                        WDFCMRESLIST ResourcesTranslated);
VOID     MesaPlatDestroy(PMESA_PLAT Plat);

/* TRUE once MMIO is mapped and a dart-sep mode is available — i.e. once
 * sep_boot() has any chance of succeeding. */
BOOLEAN  MesaPlatIsUsable(PMESA_PLAT Plat);

#endif /* APPLE_MESA_BIO_PLAT_H */
