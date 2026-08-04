# J414s AIC2 target-code characterization

Measured on 2026-08-04 before guest start, using the exact sealed internal-storage artifacts:

- m1n1 image SHA-256: `d9149af3a258c22ae0d926d398400cf5d44b889b7d8c1c250e6dc7b4bad92d1c`
- Mu image SHA-256: `ab7aed0b0938aff81c7b9ca74b96b90ea41fee07aaba6fe467613e5edb234981`
- AIC2 base: `0x28e100000`
- implemented lines: `1961`; maximum line number: `4096`
- EVENT: `base + 0xc000`
- AIC2 die-bank stride: `0x4a00`; the unused second bank starts at
  `IRQ_CFG + 0x4a00` and produces EVENT die `1`
- IRQ target field: `IRQ_CFG` bits `3:0`; delay field: bits `7:5`

## Static configuration observed in Windows

The live AIC2 `IRQ_CFG` bank contained exactly four nonzero entries:

| IRQ | raw `IRQ_CFG` | target nibble |
| ---: | ---: | ---: |
| 353 | `0x4` | 4 |
| 355 | `0x4` | 4 |
| 357 | `0x4` | 4 |
| 1335 | `0x3` | 3 |

All other implemented entries were zero. These are firmware/static values. No code-to-CPU interpretation is established for target codes 3 or 4.

## Stopped-CPU SW_SET probe

The probe used IRQ 1800. It had no ADT owner, was outside the reserved timer-reflection range `[1913, 1961)`, and had no active `HW_STATE` bit. The ten stopped CPUs were:

```text
cpu0  0x80000000   cpu1  0x80000001   cpu2  0x80000002   cpu3  0x80000003
cpu4  0x80010100   cpu5  0x80010101   cpu6  0x80010102
cpu8  0x80010200   cpu9  0x80010201   cpu10 0x80010202
```

At this pre-guest point AIC2 `CONFIG` was `0xe6000000` (disabled). The harness set only `CONFIG.ENABLE`, preserved all other bits, and restored the original value afterward. It masked and SW-cleared IRQ 1800 before each trial, changed only bits `3:0`, verified readback, issued `SW_SET`, and read the CPU-local EVENT register on every stopped CPU with DAIF masked. The same sweep was repeated with `CONFIG.PREFER_PCPU` set (`0xf6000001`); it did not change the result.

| target nibble written | observed result |
| ---: | --- |
| 0 | CPU0 read raw hardware EVENT `0x10708` (`type=1`, `IRQ=1800`) |
| 1–15 | no EVENT on any stopped CPU |

For target `0`, the SW_SET writer was varied across all ten stopped CPUs. Every writer still delivered the EVENT to CPU0. This rules out writer-local routing for the tested software source.

## Unused second-die bank

Asahi documents AIC2 as having a second, normally unused register set for multi-die support. J414s exposes the register space even though `CAP0` reports only one implemented die. The probe tested the corresponding line 1800 in that bank (`IRQ_CFG + 0x4a00`, SW_SET at `base + 0xaa00 + word_offset`) with the same target sweep and writer-origin control.

| second-bank target nibble | observed result |
| ---: | --- |
| 0 | CPU0 read raw EVENT `0x01010708` (`die=1`, `type=1`, `IRQ=1800`) |
| 1–15 | no EVENT on any stopped CPU |

With target `0`, every stopped CPU writing the second-bank SW_SET also produced the die-1 EVENT on CPU0. The second bank is therefore a working multi-die software source, not a per-CPU doorbell mechanism.

The original first-bank and second-bank `IRQ_CFG[1800]` values (`0x0`), AIC2 CONFIG (`0xe6000000`), source masks, software sources, and per-CPU DAIF values were restored by the probe. Windows must be re-booted from the sealed internal-storage profile after the stopped-CPU experiment before treating the target as usable.

## Consequence for the native-AIC plan

This does not provide a usable per-CPU target-code map. Treat AIC2 target nibbles as opaque static firmware metadata on J414s. Do not set `has_explicit_target`, do not derive private per-CPU doorbell ownership from target codes 3/4, and do not migrate Windows Fast IPI/timer paths to AIC2 private lines until a different hardware-backed routing mechanism is proven. The working second-die bank may still be useful as a globally-routed, hypervisor-owned type-1 source, but it cannot by itself replace a per-CPU transport.

The public AIC documentation likewise describes AICv2 as removing CPU affinity and using an automatic delivery heuristic, while the Linux AICv2 implementation does not expose per-IRQ affinity: [Asahi AIC documentation](https://asahilinux.org/docs/hw/soc/aic/), [Asahi AIC2 multi-die report](https://asahilinux.org/2021/12/progress-report-oct-nov-2021/), [Linux Apple AIC driver](https://codebrowser.dev/linux/linux/drivers/irqchip/irq-apple-aic.c.html).
