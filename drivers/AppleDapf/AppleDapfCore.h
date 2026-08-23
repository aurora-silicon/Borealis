/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DAPF_CORE_H
#define NTASI_APPLE_DAPF_CORE_H

/*
 * Apple DAPF (DART Aperture Filter) config contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/dapf.c, dapf.h).
 * DAPF is a small per-DART security/filter config block present on
 * T8020/T6000/T8110-class SoCs, programmed once at boot from a fixed-size
 * record array stored in an ADT property. m1n1's `dapf_init()`
 * (dapf.c:87-127):
 *
 *   1. Resolves the DART/DAPF ADT node by path (adt_path_offset_trace,
 *      dapf.c:91).
 *   2. Optionally powers the node on via PMGR if it has a non-zero
 *      "clock-gates" property (dapf.c:97-101), then powers it back off
 *      afterwards (dapf.c:120-121). Power-domain sequencing is PMGR's
 *      concern (see this repo's ApplePmgr driver) and is NOT modeled here.
 *   3. Reads the DART node's `index`-th `reg` cell as this DAPF instance's
 *      MMIO base (dapf.c:104, `adt_get_reg(..., "reg", index, &base,
 *      NULL)`). `index` comes from the known-instance table below
 *      (dapf.c:129-137).
 *   4. Dispatches on the DART node's ADT `compatible` string to one of two
 *      config record layouts (dapf.c:109-118) and programs each record's
 *      fields into MMIO registers at a fixed 0x40-byte per-record stride.
 *
 * This seam models everything above the actual `adt_getprop`/`write32`/
 * `write64`/`pmgr_adt_power_enable` calls: the two config record layouts
 * (byte-exact, compile-time asserted), the register offsets and per-record
 * stride, the r0-nibble packing, the record-count-from-property-length
 * validation (preserving m1n1's per-generation error granularity), the
 * compatible-string generation dispatch, and the known-instance
 * path/reg-index table. No MMIO, no ADT parsing, no PMGR calls -- see
 * AppleDapf.c/.h for the (stubbed, NEEDS-HARDWARE) KMDF glue that would
 * eventually supply those.
 */

#include <stddef.h>
#include <stdint.h>

/*
 * PACKING PORTABILITY -- read before moving either struct across this line.
 *
 * Both config records below are ADT-property wire layouts (m1n1's `PACKED`,
 * repos/m1n1/src/types.h:32, `__attribute__((packed))`) and must be
 * byte-exact: the DAPF ADT property is a raw array of these records as
 * firmware laid them out, not a compiler-arranged struct. GCC/Clang express
 * "no padding" with `__attribute__((packed))`; MSVC's cl.exe cannot parse
 * that attribute syntax at all (the same problem `gpu/agxkmd`'s
 * `agx_initdata.h` and `AppleDcpDcpepCore.h` solve the same way), which
 * matters here because this header may be compiled by a Windows KMDF driver
 * built with cl.exe. So the attribute becomes NTASI_DAPF_PACKED (empty under
 * MSVC), and MSVC instead gets a `#pragma pack(push, 1)` region covering
 * both structs. This is verified, not just asserted: every struct in the
 * region carries a `_Static_assert(sizeof(...))` and a per-field
 * `_Static_assert(offsetof(...))` below, so if MSVC's packing ever disagreed
 * with the GCC/Clang layout the build would fail rather than emit a driver
 * with a silently wrong DAPF record layout.
 */
#if defined(_MSC_VER)
#  define NTASI_DAPF_PACKED
#  pragma pack(push, 1)
#else
#  define NTASI_DAPF_PACKED __attribute__((packed))
#endif

/*
 * T8020-shaped config record (dapf.c:12-20, `struct dapf_t8020_config`).
 * Despite the name, this layout AND its register program are used for BOTH
 * "dart,t8020" AND "dart,t6000" DART instances -- dapf.c:109-112 dispatches
 * both compatible strings to `dapf_init_t8020()`. See
 * ntasi_dapf_generation_from_compatible() /
 * ntasi_dapf_generation_uses_t8020_layout() below.
 */
struct ntasi_dapf_t8020_config {
    uint64_t start; /* dapf.c:13 */
    uint64_t end;   /* dapf.c:14 */
    uint8_t unk1;   /* dapf.c:15 -- unknown/unused field, preserved verbatim */
    uint8_t r0_hi;  /* dapf.c:16 -- high nibble of the R0 register (dapf.c:39) */
    uint8_t r0_lo;  /* dapf.c:17 -- low nibble of the R0 register (dapf.c:39) */
    uint8_t unk2;   /* dapf.c:18 -- unknown/unused field, preserved verbatim */
    uint32_t r4;    /* dapf.c:19 -- written verbatim to the R4 register */
} NTASI_DAPF_PACKED;

_Static_assert(sizeof(struct ntasi_dapf_t8020_config) == 24,
               "dapf_t8020_config must be 24 bytes (dapf.c:12-20)");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, start) == 0, "t8020_config.start");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, end) == 8, "t8020_config.end");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, unk1) == 16, "t8020_config.unk1");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, r0_hi) == 17, "t8020_config.r0_hi");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, r0_lo) == 18, "t8020_config.r0_lo");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, unk2) == 19, "t8020_config.unk2");
_Static_assert(offsetof(struct ntasi_dapf_t8020_config, r4) == 20, "t8020_config.r4");

/* T8110-shaped config record (dapf.c:45-56, `struct dapf_t8110_config`). */
struct ntasi_dapf_t8110_config {
    uint64_t start;    /* dapf.c:46 */
    uint64_t end;      /* dapf.c:47 */
    uint32_t r20;      /* dapf.c:48 -- written verbatim to the R20 register (t8110 only) */
    uint32_t unk1;     /* dapf.c:49 -- unknown/unused field, preserved verbatim */
    uint32_t r4;       /* dapf.c:50 -- written verbatim to the R4 register */
    uint32_t unk2[5];  /* dapf.c:51 -- unknown/unused field, preserved verbatim */
    uint8_t unk3;      /* dapf.c:52 -- unknown/unused field, preserved verbatim */
    uint8_t r0_hi;     /* dapf.c:53 -- high nibble of the R0 register (dapf.c:80) */
    uint8_t r0_lo;     /* dapf.c:54 -- low nibble of the R0 register (dapf.c:80) */
    uint8_t unk4;      /* dapf.c:55 -- unknown/unused field, preserved verbatim */
} NTASI_DAPF_PACKED;

_Static_assert(sizeof(struct ntasi_dapf_t8110_config) == 52,
               "dapf_t8110_config must be 52 bytes (dapf.c:45-56)");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, start) == 0, "t8110_config.start");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, end) == 8, "t8110_config.end");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, r20) == 16, "t8110_config.r20");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, unk1) == 20, "t8110_config.unk1");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, r4) == 24, "t8110_config.r4");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, unk2) == 28, "t8110_config.unk2");
_Static_assert(sizeof(((struct ntasi_dapf_t8110_config *)0)->unk2) == 20, "t8110_config.unk2[5]");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, unk3) == 48, "t8110_config.unk3");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, r0_hi) == 49, "t8110_config.r0_hi");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, r0_lo) == 50, "t8110_config.r0_lo");
_Static_assert(offsetof(struct ntasi_dapf_t8110_config, unk4) == 51, "t8110_config.unk4");

/* NTASI_DAPF_PACK_POP -- end of the byte-exact wire-ABI region opened above. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* ---------------------------------------------------------------------- */
/* Register offsets and per-record stride.                                 */
/* t8020 program: dapf.c:36-40. t8110 program: dapf.c:77-82 (superset: adds */
/* R20).                                                                    */
/* ---------------------------------------------------------------------- */

#define NTASI_DAPF_REG_R0    0x00u /* dapf.c:39,80: (r0_hi<<4)|r0_lo */
#define NTASI_DAPF_REG_R4    0x04u /* dapf.c:36,77: r4 verbatim */
#define NTASI_DAPF_REG_START 0x08u /* dapf.c:37,78: start, 64-bit write */
#define NTASI_DAPF_REG_END   0x10u /* dapf.c:38,79: end, 64-bit write */
#define NTASI_DAPF_REG_R20   0x20u /* dapf.c:81: r20 verbatim, t8110 only */

/* dapf.c:40,82: `base += 0x40` after each record -- the byte distance
 * between consecutive records' registers within one DAPF instance. */
#define NTASI_DAPF_ENTRY_STRIDE 0x40u

/* Every register offset used by either generation's program must fit
 * entirely within one 0x40-byte record slot, so consecutive records' writes
 * never overlap. */
_Static_assert(NTASI_DAPF_REG_START + 8u <= NTASI_DAPF_ENTRY_STRIDE,
               "start (64-bit write at +0x08) must fit within one entry slot");
_Static_assert(NTASI_DAPF_REG_END + 8u <= NTASI_DAPF_ENTRY_STRIDE,
               "end (64-bit write at +0x10) must fit within one entry slot");
_Static_assert(NTASI_DAPF_REG_R20 + 4u <= NTASI_DAPF_ENTRY_STRIDE,
               "r20 (32-bit write at +0x20) must fit within one entry slot");

/* Byte offset of record `index`'s registers from the DAPF instance's MMIO
 * base (dapf.c:40,82: `base += 0x40` each loop iteration, so record i's
 * base is original_base + 0x40*i). */
uint64_t ntasi_dapf_entry_offset(uint32_t index);

/* R0 register value: (r0_hi << 4) | r0_lo (dapf.c:39,80). */
uint32_t ntasi_dapf_r0_value(uint8_t r0_hi, uint8_t r0_lo);

/* ---------------------------------------------------------------------- */
/* Record-array length validation (dapf.c:26-33 t8020; dapf.c:62-74 t8110). */
/* ---------------------------------------------------------------------- */

enum ntasi_dapf_status {
    NTASI_DAPF_OK = 0,
    NTASI_DAPF_ERR_ARGUMENT = -1,   /* NULL output pointer */
    NTASI_DAPF_ERR_EMPTY = -2,      /* property length is zero */
    NTASI_DAPF_ERR_LENGTH = -3,     /* length is not a multiple of the record size */
    NTASI_DAPF_ERR_GENERATION = -4, /* unrecognized `compatible` string (dapf.c:115-117) */
};

/*
 * Validate an ADT property length against the t8020-shaped record size and
 * return the record count. dapf.c:28 combines "no property pointer" / "zero
 * length" / "length not a multiple of the record size" into a single check
 * and a single error message; this seam reports EMPTY vs. LENGTH separately
 * for clearer host-test failures, while rejecting exactly the same inputs
 * m1n1 does (the ADT-lookup-failed case, "no property pointer", is not
 * representable here since this function only ever sees a length, not the
 * ADT lookup result -- that check belongs to the caller, same as the rest of
 * the ADT plumbing this seam does not model).
 */
enum ntasi_dapf_status ntasi_dapf_t8020_config_count(uint32_t prop_length, size_t *count);

/*
 * Validate an ADT property length against the t8110-shaped record size and
 * return the record count. dapf.c:64 and dapf.c:69 are ALREADY two separate
 * checks in m1n1 (with two different log messages), so EMPTY vs. LENGTH here
 * mirrors that directly (unlike the t8020 case above, where the split is a
 * deliberate refinement of a single combined m1n1 check).
 */
enum ntasi_dapf_status ntasi_dapf_t8110_config_count(uint32_t prop_length, size_t *count);

/* ---------------------------------------------------------------------- */
/* Generation dispatch (dapf.c:109-118).                                   */
/* ---------------------------------------------------------------------- */

enum ntasi_dapf_generation {
    NTASI_DAPF_GEN_T8020,   /* adt_is_compatible(node, "dart,t8020"), dapf.c:109-110 */
    NTASI_DAPF_GEN_T6000,   /* adt_is_compatible(node, "dart,t6000"), dapf.c:111-112 */
    NTASI_DAPF_GEN_T8110,   /* adt_is_compatible(node, "dart,t8110"), dapf.c:113-114 */
    NTASI_DAPF_GEN_UNKNOWN, /* dapf.c:115-117: unrecognized -> error, no guess */
};

/*
 * Maps a DART ADT `compatible` string to the DAPF generation dapf_init()
 * would select (dapf.c:109-117). This models an exact match against the
 * three literal strings m1n1 checks, standing in for `adt_is_compatible()`
 * (which is not itself ported here -- it walks a possibly-multi-string ADT
 * property, an ADT-parsing concern out of scope for this seam; callers are
 * expected to have already resolved which single compatible string, if any,
 * matched). Anything else -- including NULL -- is NTASI_DAPF_GEN_UNKNOWN,
 * matching m1n1's fail-closed "unknown type" branch (dapf.c:115-117).
 */
enum ntasi_dapf_generation ntasi_dapf_generation_from_compatible(const char *compatible);

/* True for T8020 and T6000 (dapf.c:109-112: both dispatch to
 * dapf_init_t8020(), i.e. both use struct ntasi_dapf_t8020_config and its
 * 4-register program). False for T8110 (its own 5-register program) and for
 * UNKNOWN. */
int ntasi_dapf_generation_uses_t8020_layout(enum ntasi_dapf_generation gen);

/* ---------------------------------------------------------------------- */
/* Known DAPF instances (dapf.c:129-137, `dapf_entries[]`).                */
/* ---------------------------------------------------------------------- */

struct ntasi_dapf_known_entry {
    const char *path;
    int reg_index; /* the `index` argument dapf_init_all() passes to
                     * dapf_init(), i.e. which DART `reg` cell is this DAPF
                     * instance's MMIO base. */
};

/* path/reg_index-terminated with {NULL, -1}, mirroring m1n1's
 * dapf_entries[] sentinel (dapf.c:136). */
extern const struct ntasi_dapf_known_entry ntasi_dapf_known_entries[];
extern const size_t ntasi_dapf_known_entry_count; /* excludes the {NULL,-1} sentinel */

/* Looks up `path` in ntasi_dapf_known_entries (exact string match) and
 * returns its DART `reg` cell index, or -1 if `path` is not a known DAPF
 * instance path (dapf.c:139-156: dapf_init_all() only ever calls dapf_init()
 * for paths present in this table). */
int ntasi_dapf_reg_index_for_path(const char *path);

#endif /* NTASI_APPLE_DAPF_CORE_H */
