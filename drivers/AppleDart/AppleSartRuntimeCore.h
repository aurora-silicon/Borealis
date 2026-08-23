/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SART_RUNTIME_CORE_H
#define NTASI_APPLE_SART_RUNTIME_CORE_H

#include "AppleSartCore.h"

enum ntasi_sart_runtime_result {
    NTASI_SART_RUNTIME_OK = 0,
    NTASI_SART_RUNTIME_ERR_ARGUMENT = -20,
    NTASI_SART_RUNTIME_ERR_NO_SPACE = -21,
    NTASI_SART_RUNTIME_ERR_NOT_FOUND = -22,
    /* At least one entry still read back armed after being cleared. */
    NTASI_SART_RUNTIME_ERR_NOT_CLEARED = -23,
};

struct ntasi_sart_runtime_ops {
    uint32_t (*read32)(void *opaque, uint32_t offset);
    void (*write32)(void *opaque, uint32_t offset, uint32_t value);
    void (*write_barrier)(void *opaque);
};

struct ntasi_sart_runtime {
    const struct ntasi_sart_params *params;
    struct ntasi_sart_runtime_ops ops;
    void *opaque;
    uint16_t protected_entries;
    uint16_t used_entries;
};

/*
 * Scans firmware-programmed entries and permanently protects each nonzero
 * one. Callers must serialize add/remove operations around this small core.
 */
int ntasi_sart_runtime_init(struct ntasi_sart_runtime *runtime,
                            const struct ntasi_sart_params *params,
                            const struct ntasi_sart_runtime_ops *ops,
                            void *opaque);

int ntasi_sart_runtime_add(struct ntasi_sart_runtime *runtime,
                           uint64_t paddr, uint64_t size,
                           unsigned int *entry);

int ntasi_sart_runtime_remove(struct ntasi_sart_runtime *runtime,
                              uint64_t paddr, uint64_t size);

/* Clears only entries owned by this runtime; firmware entries survive. */
void ntasi_sart_runtime_clear_owned(struct ntasi_sart_runtime *runtime);

/*
 * Close the WHOLE SART window, including entries this runtime never added.
 *
 * WHY THIS EXISTS, and why clear_owned() is not enough.  SART is an ALLOW
 * list: an armed entry PERMITS ANS DMA to that physical range and can never
 * reject another master's traffic.  Measured on live J414s/T6020 hardware
 * (2026-07-30), iBoot hands the OS five armed entries covering its own ANS
 * buffers -- and leaves the ANS coprocessor RUNNING.  Windows reclaims that
 * memory as conventional RAM seconds later.  clear_owned() revokes only what
 * this driver added, so on every profile those five iBoot windows stay open
 * over RAM the OS is now using for anything at all.  That is a live DMA path
 * into arbitrary kernel memory.
 *
 * Every entry is cleared unconditionally and then READ BACK, because a revoked
 * permission the hardware did not actually take is a window that is still
 * open and must not be reported as shut.
 *
 * ORDERING REQUIREMENT: only call this once the coprocessor's run bit is
 * confirmed clear.  Revoking a grant under a live IOP is worse than the open
 * window -- an in-flight transfer would fault instead of completing.
 *
 * @param still_armed  Optional.  Receives the number of entries that still
 *                     read back with a nonzero flags byte, i.e. 0 when the
 *                     window is provably shut.  Also set on the argument-error
 *                     path, so a caller never reads an uninitialised count.
 *
 * Returns NTASI_SART_RUNTIME_OK only when every entry read back clear.
 */
int ntasi_sart_runtime_close_all(struct ntasi_sart_runtime *runtime,
                                 unsigned int *still_armed);

/*
 * Read back one live SART entry, decoded.  Pure observation: touches no state
 * and writes no register.
 *
 * Exists so a driver can report the filter's TRUE hardware state rather than
 * its own bookkeeping, which can itself be wrong.  `entry` must be <
 * NTASI_SART_MAX_ENTRIES.
 */
int ntasi_sart_runtime_read(struct ntasi_sart_runtime *runtime,
                            unsigned int entry, uint8_t *flags,
                            uint64_t *paddr, uint64_t *size);

#endif
