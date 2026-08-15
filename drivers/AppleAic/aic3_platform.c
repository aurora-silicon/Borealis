/* SPDX-License-Identifier: MIT */
#include "aic3_platform.h"

struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED |
                 NTASI_AIC3_CSRT_FLAG_FAST_IPI |
                 NTASI_AIC3_CSRT_FLAG_LOCAL_FAST_IPI,
        .chip_id = UINT32_C(0x6050),
        .board_id = UINT32_C(0x8),
        .controller_base = UINT64_C(0x280400000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x280440000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 3104,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 4,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = UINT64_C(0x2100000000),
        .aic_soc_offset_stride = UINT64_C(0x4000000000),
        /* Full T6050/M5 Pro topology used by the current-generation fixture. */
        .reserved = {18, 0, 0, 0},
    };
}

/*
 * T8142 / J813.  Provenance, field by field, from m1n1's src/aic.c on the live
 * machine (it prints the summary line
 *   "AIC3 with 1/2 dies, 2400/4096 IRQs, reg_size:40004, config:10000,
 *    extintrcfg_stride:04a00, intmaskset_stride:04a00, intmaskclear_stride:04a00"):
 *
 *   controller_base   ADT /arm-io/aic reg[0]
 *   event_base        controller_base + ADT `aic-iack-offset` (0x40000)
 *   nr_irq, nr_die    CAP0 read at controller_base + ADT `cap0-offset`
 *   max_irq, max_die  MAXNUMIRQ read at + ADT `maxnumirq-offset`
 *   config_offset     ADT `extint-baseaddress`
 *   strides           ADT `extintrcfg-stride` / `intmaskset-stride` /
 *                     `intmaskclear-stride`
 *
 * THE STRIDES MUST COME FROM THE ADT, NOT BE DERIVED.  aic23_init() computes a
 * fallback of 0x4800 from the register layout and the ADT then overrides it
 * with 0x4a00; a CSRT that recomputes instead of copying is 0x200 wrong per
 * die.  It happens not to matter while nr_die == 1, which is exactly what
 * would make the mistake survive review and bite on a two-die part.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8142_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        /*
         * VALUES_RESOLVED only.  T6050 also claims FAST_IPI/LOCAL_FAST_IPI,
         * but fast IPI is unverified on T8142 and there is no aic3 sibling to
         * aic2_ipi.c -- and since nothing in the tree currently reads either
         * flag, claiming them would be an unfalsifiable assertion rather than
         * a capability.  Set them when an IPI path is actually proven.
         */
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x8142),
        .board_id = UINT32_C(0x24), /* J813, from m1n1's "Board-ID: 0x24" */
        .controller_base = UINT64_C(0x381000000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x381040000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 2400,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 2,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        /*
         * Unmeasured on T8142, and deliberately not copied from T6050.  No
         * consumer reads either field today, and with nr_die == 1 there is no
         * die-to-die arithmetic to get wrong; a wrong non-zero value would be
         * strictly worse than an honest zero.
         */
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        /*
         * reserved[0] IS THE CPU COUNT.  AIC3 has no main_cpu_count field, so
         * from_aic3() (aic_native.c:133) reads it from here and rejects 0 --
         * a fixture that leaves reserved zeroed fails registration with no
         * hint as to why.  J813 is 10 cores: 6 E + 4 P.
         */
        .reserved = {10, 0, 0, 0},
    };
}

/*
 * Windows' ARM64 PnP interrupt arbiter accepts GSIVs only in [32, 1024).
 * Both lines below sit in GIC's reserved 1024..4095 gap and are refused
 * outright -- observed as problem=12, CM_PROB_NO_VALID_LOG_CONFIG -- so
 * firmware publishes a low legal number and records the true line here.
 *
 * The published numbers were not free choices. A walk of every ADT node
 * carrying an `interrupts` property on this machine found 443 distinct lines,
 * 249 of them inside [32, 1024), and neither 995 nor 996 among them. That has
 * to be checked rather than assumed: translation is otherwise the identity, so
 * publishing a number that is ALSO a live physical line would silently deliver
 * some other device's interrupts under this device's INTID. 997 was added for
 * usb-drd0 on 2026-08-15 by re-running the same walk: of 980..999 only 984 is
 * claimed, so 997 is free.
 *
 * usb-drd0's ADT `interrupts` is <1511 1512 1513 1514 1489> and 1511, index 0,
 * is the DWC3/xHCI controller line -- the same index T8103 published as its
 * lone 777. Only the left port is aliased: usb-drd1 carries the debug proxy's
 * own cable and m1n1 removes it from the guest device tree entirely.
 *
 * J414s publishes 37..46 for its own aliases. Those are not portable here --
 * 37 is a real line on T8142.
 */
static const struct ntasi_csrt_alias_entry_v1 t8142_aliases[] = {
    {995, 1277}, /* dockchannel-mtp: built-in keyboard + trackpad */
    {996, 1155}, /* ans: internal NVMe storage */
    {997, 1511}, /* usb-drd0: left Type-C port, xHCI host */
};

_Static_assert(sizeof(t8142_aliases) / sizeof(t8142_aliases[0]) ==
                   NTASI_AIC3_T8142_ALIAS_COUNT,
               "T8142 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8142_aliases(size_t *count)
{
    *count = sizeof(t8142_aliases) / sizeof(t8142_aliases[0]);
    return t8142_aliases;
}
