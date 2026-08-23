/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Aurora substitution for Neptune's npt_workaround.h.
 *
 * Upstream this exposes flags the *host* GPU backend reports through the
 * virtio ring, and the guest gates shader and cap patches on them.  By its own
 * documentation those bits "compensate for a specific host backend's defects,
 * not general correctness" -- so they are backend-specific code living in the
 * DDI layer, and are the second instance of the transport/backend conflation
 * recorded in umd/README.md SS10.3.
 *
 * The bit values are preserved so the vendored shader and DXBC translation
 * units compile and behave identically; the reporting mechanism is replaced.
 * Aurora's backend is AGX through DXVK, for which no quirk is yet known, so
 * every bit reads clear and every patch stays off.  When an AGX quirk is
 * identified this is where it is turned on -- the call sites already exist in
 * the vendored code, which is the useful part of inheriting them.
 */

#ifndef NPT_WORKAROUND_H
#define NPT_WORKAROUND_H

#include <stdint.h>

/* Wire values preserved verbatim from the upstream header so that the
 * vendored translation units are byte-for-byte unmodified. */
#define NPT_WA_FLAGS_PRESENT                     (1u << 31)
#define NPT_WA_WIDEN_SCALAR_VS_INPUT_MASK        (1u << 0)
#define NPT_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT  (1u << 1)
#define NPT_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT  (1u << 2)
#define NPT_WA_SYNTHESIZE_IO_SIGNATURE_FROM_SHDR (1u << 3)

#define NPT_RING_WORKAROUND_OFFSET 160u

/* Aurora: no AGX quirk is known, so no patch is applied.  Returning 0 is the
 * correct default and matches upstream's own contract -- "a backend that needs
 * none leaves them all clear".  It is a function rather than a constant so
 * that enabling a quirk later needs no change in the vendored callers. */
static inline uint32_t npt_host_workaround_flags(void) { return 0u; }

#endif /* NPT_WORKAROUND_H */
