/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * UMD registration: building the REG_MULTI_SZ that dxgkrnl reads to find us.
 *
 * This is step 1 of the two-step UMD load (umd/README.md §1.6.1): the runtime
 * asks dxgkrnl for the UMD filename at a KMTUMDVERSION index, and dxgkrnl
 * answers from the adapter's `UserModeDriverName` value.  Get this wrong and
 * the driver is simply never loaded -- with no error anywhere, because from
 * the runtime's point of view the adapter merely has no UMD.
 *
 * THE TRAP THIS FILE EXISTS FOR
 * -----------------------------
 * `UserModeDriverName` is REG_MULTI_SZ and the *position* of each string is
 * the KMTUMDVERSION index (d3dkmthk.h:1830-1839: DX9=0, DX10=1, DX11=2,
 * DX12=3).  It is therefore tempting to "skip" DX9 by leaving an empty string
 * at index 0 and putting the real driver at 1 and 2.
 *
 * That silently truncates the whole value.  A REG_MULTI_SZ is a run of
 * NUL-terminated strings ended by an *empty* string -- so a zero-length entry
 * at index 0 terminates the sequence there, and indices 1 and 2 do not exist
 * as far as the registry is concerned.  The driver would then never be found
 * at any index, and the registry value would still look plausible in regedit.
 *
 * So the invariant is: **the list must be dense from index 0 up to the highest
 * index registered, with no zero-length entry anywhere.**  This module builds
 * and checks exactly that, and it is host-tested because there is no way to
 * observe the failure short of a machine that will not bind.
 *
 * (Reasoning from the REG_MULTI_SZ encoding rather than from a WDK header;
 * the encoding is what makes the failure mode invisible.)
 */

#ifndef AURORA_UMD_REGISTRATION_H
#define AURORA_UMD_REGISTRATION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors KMTUMDVERSION (d3dkmthk.h:1830-1839) and, deliberately, the
 * AGXW_UMD_INDEX_* constants in drivers/AppleAgxWddm/core/agxw_contract.h.
 * The Windows-side translation unit asserts the two agree; see
 * umd/ddi/aurora_registration_assert.c. */
enum aurora_umd_index {
    AURORA_UMD_INDEX_DX9  = 0,
    AURORA_UMD_INDEX_DX10 = 1,
    AURORA_UMD_INDEX_DX11 = 2,
    AURORA_UMD_INDEX_DX12 = 3,
    AURORA_UMD_INDEX_COUNT
};

/* The indices this driver is registered at.  DX10 because that is the rung it
 * serves; DX11 because MEASURED evidence (README §1.6.6 finding 4) shows
 * d3d10.dll and d3d10_1.dll both statically import d3d11.dll, so both indices
 * reach the *same* negotiator and the *same* acceptance table -- which is what
 * makes registering at both coherent rather than merely harmless.
 *
 * Must equal AGXW_UMD_REGISTERED_INDEX_MASK; asserted at the Windows boundary
 * so the INF and the miniport cannot drift apart. */
#define AURORA_UMD_REGISTERED_INDEX_MASK \
    ((1u << AURORA_UMD_INDEX_DX10) | (1u << AURORA_UMD_INDEX_DX11))

/* Placeholder occupying an index the driver does not serve.
 *
 * It has to be a *non-empty* name (see the trap above), and it must not be a
 * DLL that could actually load: if the D3D9 runtime found a real DLL at index
 * 0 it would call the D3D9 `OpenAdapter` entry point, which this driver does
 * not export, and the failure would surface later and less clearly.  Naming
 * the driver's own DLL is the honest choice -- the file exists and is
 * catalogued, and D3D9 fails immediately and locally at GetProcAddress rather
 * than on a filename that resolves to nothing. */
#define AURORA_UMD_PLACEHOLDER_IS_SELF 1

/* Longest value this module will build, in characters including the final
 * terminator.  MAX_PATH per entry, four entries, plus terminators. */
#define AURORA_UMD_MULTISZ_MAX 1088u

/* Build the REG_MULTI_SZ payload for `mask`, as a run of NUL-terminated
 * narrow strings ending in a second NUL.
 *
 * `driver_name` is the file name registered at every index in `mask`;
 * indices below the highest set bit that are not in `mask` receive the
 * placeholder.  Indices above the highest set bit are omitted entirely --
 * that is legal, because truncation only matters below a registered index.
 *
 * Returns the number of characters written including the final terminator, or
 * 0 if the arguments are unusable or the result would not fit.  Never writes a
 * partial value.
 */
size_t aurora_umd_build_multisz(uint32_t mask,
                                const char *driver_name,
                                char *out,
                                size_t cap);

/* Validate a REG_MULTI_SZ payload of `len` characters (including the final
 * terminator) against the invariant above.  `expect_mask` is the set of
 * indices that must resolve to `driver_name`.
 *
 * This is the check that would have caught a hand-edited INF, so it is
 * deliberately strict: it rejects a truncating empty entry, a missing final
 * terminator, and any index in `expect_mask` that does not name the driver. */
bool aurora_umd_validate_multisz(const char *data,
                                 size_t len,
                                 uint32_t expect_mask,
                                 const char *driver_name);

/* Number of entries in a REG_MULTI_SZ payload, or 0 if it is malformed. */
size_t aurora_umd_multisz_count(const char *data, size_t len);

/* Pointer to entry `index`, or NULL if absent/malformed. */
const char *aurora_umd_multisz_entry(const char *data,
                                     size_t len,
                                     size_t index);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_UMD_REGISTRATION_H */
