/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Overflow-checked private-object size arithmetic.
 *
 * Why this is its own host-tested seam: every pfnCalcPrivate*Size entry point
 * returns a SIZE_T that the D3D runtime allocates and then hands straight back
 * as the driver-private storage for the matching pfnCreate* call.  The runtime
 * does not re-derive or bound-check that number.  An arithmetic overflow in a
 * size computation therefore becomes a heap buffer overflow inside the calling
 * process the moment the driver writes its object header -- with no failure
 * path in between, because the DDI has no way to say "that size was wrong".
 *
 * Every routine here returns AURORA_UMD_SIZE_INVALID on overflow, and the DDI
 * layer turns that into a refusal.  Refusing to create an object is a
 * recoverable error for the application; a silent wrap is not.
 */

#ifndef AURORA_UMD_OBJSIZE_H
#define AURORA_UMD_OBJSIZE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sentinel returned by every routine below when the result is not
 * representable.  Chosen so that a caller which ignores the check allocates an
 * absurd size and fails loudly rather than under-allocating quietly. */
#define AURORA_UMD_SIZE_INVALID UINT64_MAX

/* Hard ceiling on any single private allocation.  The DDI imposes none; this
 * bound exists so that a nonsense descriptor from a hostile or buggy caller is
 * rejected by arithmetic rather than by the allocator. 256 MiB is far above
 * any plausible private-object size and far below SIZE_MAX on ARM64. */
#define AURORA_UMD_PRIVATE_SIZE_MAX (256u * 1024u * 1024u)

/* Alignment every private object header is rounded to.  16 bytes matches the
 * strictest scalar alignment on AArch64 and keeps embedded arrays aligned. */
#define AURORA_UMD_PRIVATE_ALIGN 16u

bool aurora_umd_size_add(uint64_t a, uint64_t b, uint64_t *out);
bool aurora_umd_size_mul(uint64_t a, uint64_t b, uint64_t *out);

/* Round `value` up to AURORA_UMD_PRIVATE_ALIGN.  Returns
 * AURORA_UMD_SIZE_INVALID if the rounded value would exceed the ceiling. */
uint64_t aurora_umd_size_align(uint64_t value);

/* base + count * element, aligned and range-checked. */
uint64_t aurora_umd_private_size(uint64_t base, uint64_t count, uint64_t element);

/* Subresource count for a texture, which is what drives the per-resource
 * private array length.  Returns 0 when the descriptor is not representable
 * (mip_levels or array_size zero, or the product out of range). */
uint32_t aurora_umd_subresource_count(uint32_t mip_levels, uint32_t array_size);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_UMD_OBJSIZE_H */
