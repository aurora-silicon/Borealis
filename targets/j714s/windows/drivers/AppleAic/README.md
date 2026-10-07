# Apple Interrupt Controller — HAL Extension

This directory is **not a KMDF driver**. AIC3 (and the vGIC Windows actually
sees under m1n1's EL2) is the machine's interrupt controller, so on real
Windows-on-ARM64 it has to be serviced by a **HAL extension** — a small PE
the HAL loads and calls through a private `HALEXTENSION`/`ImportTable` ABI
extremely early in boot, before any ordinary PnP driver (KMDF included) can
run. There is deliberately no `.inx`/`.vcxproj` in this directory: inventing
a KMDF project shape for a HAL extension would misrepresent what kind of
binary this is. See "Packaging (HAL extension, not KMDF)" below for what a
real build target looks like and why it isn't here.

## Native generations and the legacy vGIC track

Apple Silicon's interrupt story under Windows has two halves, both folded
into this one HAL-extension directory because both ultimately feed the same
guest-visible interrupt path:

1. **AIC1 base-M1 native track** (`aic1_*.c/.h`) — the T8103 controller
   contract: its in-aperture EVENT register, explicit per-line CPU target
   bitmap, 896/1024 IRQ geometry, auto-mask/EOI lifecycle, and Fast-IPI
   event path.
2. **AIC2 j316s native track** (`aic2_*.c/.h`) — the T6000 controller
   contract adapted from the AIC3 model and pinned to the live J316s ADT,
   Asahi's `apple,aic2` implementation, and the campaign's m1n1 traces.
   It validates the CSRT payload, computes every bank address, models
   event/EOI state, and encodes local/global Fast IPIs without touching MMIO.
3. **AIC3 native track** (`aic3_*.c/.h`) — the real Apple Interrupt
   Controller v3 hardware: register layout, event decode, mask-set/clear
   bank addressing, and the CSRT vendor-data contract a UEFI/Project Mu
   producer resolves from ADT and a HAL extension consumer validates before
   touching MMIO.
4. **vGIC-under-EL2 track** (`vgic_*.c/.h`) — Apple SoCs have **no physical
   GIC**. The CPU interface (`ICH_*`/`ICC_*` EL2 registers) is real
   hardware since M1, but the distributor, redistributors, and all
   list-register bookkeeping are entirely m1n1's software emulation,
   running in its hypervisor at EL2. This is what a stock Windows ARM64
   GIC driver actually talks to when running under m1n1 — hence "vGIC",
   not "GIC".

Both tracks are ported from MIT-licensed sources, contain no MMIO/UEFI/WDK
dependency, and are exercised entirely on the host — see `tests/`.

## Files, verbatim from their WindowsASi seams

Every file below was copied byte-for-byte from
`~/Developer/WindowsASi/src/<seam>/` with its MIT SPDX header and m1n1/
Project-Mu provenance comments intact. Nothing was renamed or reformatted;
only the test files' `#include` paths were adjusted for the `tests/`
subdirectory (`"aic3_layout.h"` → `"../aic3_layout.h"`, etc.), matching the
`AppleSpiHid` template's own convention for the same move.

### AIC3 native track — from `src/aic3-core`

| File | Role |
| --- | --- |
| `aic3_csrt.h` | The versioned 144-byte CSRT vendor-data payload (`struct ntasi_aic3_csrt_v1`), `_Static_assert`-pinned offsets/size. |
| `aic3_csrt_table.c/.h` | Builds/parses the complete ACPI CSRT envelope (header + one interrupt-controller group/descriptor) around that payload, plus the shared ACPI checksum helper. |
| `aic3_layout.c/.h` | Turns a validated CSRT payload into MMIO offsets: per-die stride computation, `decode_irq`/`bank_address`/`config_address`, and the raw AIC3 event-word decoder (die/type/irq fields). |
| `aic3_platform.c/.h` | The J714s/T6050 host fixture (`ntasi_aic3_t6050_fixture`) — a **fixture**, not a general answer; real firmware must resolve these values from a live ADT, not trust this on an unknown board. |
| `aic3_runtime.c/.h` | The begin-event/complete-event (IRQ-ack/EOI) state machine a HAL extension's interrupt-service path would drive: spurious/line/IPI classification, the mask-clear EOI write. |
| `emit_aic3_csrt.c` | Standalone tool: writes the T6050 fixture's CSRT bytes to a file, for offline inspection or feeding into a UEFI/Project Mu CSRT producer. |

### AIC2 j316s native track

| File | Role |
| --- | --- |
| `aic2_csrt.h` | Versioned 144-byte, pointer-free AIC2 firmware/HAL payload. It distinguishes the global CONFIG enable register from the per-IRQ configuration bank. |
| `aic2_layout.c/.h` | Fail-closed AIC2 layout validation and bank/config/event address calculation. |
| `aic2_platform.c/.h` | T6000/J316s fixture: AIC2 at `0x28e100000`, event at `+0xc000`, 1806/4096 IRQs, one implemented die, and 10 main CPUs. |
| `aic2_runtime.c/.h` | Event acceptance and EOI/re-enable state machine. |
| `aic2_ipi.c/.h` | Local/global Fast-IPI request encoding from MPIDRs. |

The AIC2 values come from three permitted layers: Asahi Linux
`drivers/irqchip/irq-apple-aic.c` and `t600x-die0.dtsi`, the saved J316s ADT,
and repeated local m1n1 traces. The fixture intentionally leaves `board_id`
zero because no clean source establishes a numeric encoding for the ADT
string `J316s`.

### AIC1 base-M1 native track

| File | Role |
| --- | --- |
| `aic1_csrt.h` | Versioned 144-byte T8103 firmware/HAL payload. |
| `aic1_layout.c/.h` | AIC1 EVENT, target-bitmap, software/mask bank, capability, and range validation. |
| `aic1_platform.c/.h` | T8103/base-M1 fixture: controller `0x23b100000`, 896 implemented IRQs, 1024 maximum IRQs, and eight CPUs. |
| `aic1_runtime.c/.h` | Hardware event, timer/PMU, Fast-IPI, and EOI/re-arm state machine. |

### Shared native HAL contract

`aic_native.c/.h` validates any of the three 144-byte generation payloads and
normalizes them into one fail-closed layout/runtime interface for the Windows
adapter. It preserves AIC1's explicit CPU-target register while sharing the
event, auto-mask, EOI, timer, and Fast-IPI semantics common to AIC1, AIC2, and
AIC3. The T6050/current-generation fixture carries its 18-CPU topology through
the reserved ABI tail without changing the payload size.

### vGIC-under-EL2 track

| File | Seam | Role |
| --- | --- | --- |
| `vgic_lr_model.c/.h` | `src/vgic-model` | `ICH_VTR_EL2` list-register **count** decode, `ICH_ELRSR_EL2` free-LR selection, and the SGI/virq ring overflow accounting — mirrors `integration/m1n1/0003-vgic-listreg-count-and-overflow.patch` exactly (m1n1 cannot be cross-built on this host, so this pins the patch's arithmetic before it ever runs on T6050). |
| `vgic_gicv3.c/.h` | `src/vgic-gicv3-core` | `ICH_LR<n>_EL2` field pack/unpack (including a **latent upstream bug** this seam deliberately reproduces rather than silently fixing — see the header comment), `ICC_SGI1R_EL1`/SGI decode, and `GICD_*`/`GICR_*` banked-register offset math. Complements `vgic_lr_model` without duplicating any constant or test. |
| `vgic_acpi.c/.h`, `emit_vgic_acpi.c` | `src/vgic-acpi-core` | Emits/validates the MADT (GICC×N + GICD + GICR, never an ITS) and GTDT that describe m1n1's emulated GICv3 to the Windows ARM64 guest, plus `ntasi_vgic_acpi_gate()`, a consistency gate against a caller-supplied manifest. Carries fixtures for M1/T8103 (the confirmed physical test machine), T6050/J714s, and both T6020/M2 Pro CPU bins — every fixture's open caveats (e.g. `Aff2` unknown pending an `MPIDR_EL1` capture) are documented in the seam's own README and repeated, not resolved, here. |

Nothing in this directory invents a hardware constant beyond what its
originating seam already pinned against a cited source line or a captured
fixture. Where a seam's README calls a value UNKNOWN or PROVISIONAL (T6050/
T8103 `Aff2`, the T6020 10-core bin's exact populated cores), that caveat is
preserved, not resolved.

## Honest status

| Layer | Status |
| --- | --- |
| Register/ABI/ACPI-table contract (every `.c`/`.h` above) | portable, host-tested, no MMIO/UEFI/WDK dependency; the matching Project Mu branch now produces this exact AIC2 CSRT payload |
| CSRT/MADT/GTDT table emitters | build and run on the host (`emit_aic3_csrt`, `emit_vgic_acpi`), produce real bytes for offline inspection |
| Actual HAL-extension binary (loaded by the real Windows HAL, driving live MMIO, wired into `HalpInterruptXxx`) | implemented in `../../HalExtAppleInterruptController`; it fails closed unless the exact Windows 26100.1 public-PDB-derived signatures, CSRT bytes, live AIC2 capabilities, and MMIO extent match. WDK 26100 Debug and Release builds pass `/W4 /WX`, InfVerif, Inf2Cat, PE/export checks, and isolated bench signing. Hardware acceptance remains pending. |
| Which track j316s uses | native AIC2. Project Mu publishes native MADT/GTDT plus the AIC2 CSRT, and the small m1n1 bridge converts Apple FIQ delivery into AIC EVENT/virtual-IRQ delivery without advertising a GIC. The vGIC files remain a separate historical/reference track. |

## Packaging (HAL extension, not KMDF)

A HAL extension is not a KMDF PnP driver. The repository-root
`HalExtAppleInterruptController` project is the loadable native PE and consumes
the portable AIC2 files in this directory. Its INF/catalog package supplies the
Windows HAL-extension metadata used for offline servicing into both WinPE
indexes; it is not a conventional device-start path. Private HAL registration
entry points are never guessed dynamically: the adapter admits one exact
26100.1 kernel image only after checking its PE identity and public-symbol-
derived instruction signatures.

The complete build, signing, WIM-injection, lifecycle, and promotion evidence
is maintained in `../../drivers/AicHal/README.md`. That document is the
authority for the current native AIC2 stack; the vGIC tables/tests here remain
available for the distinct emulated-GIC path.

## Running the host tests

```sh
sh tests/run-host-tests.sh
```

This is the acceptance gate for this directory: it builds and runs each
seam's test suite exactly as it ran in its own WindowsASi directory (same
sources, same `-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`
flags), just re-pathed one level down into `tests/`:

- `aic3_layout`, `aic3_csrt_table`, `aic3_runtime` (AIC3 track)
- `vgic_lr_model`, `vgic_gicv3`, `vgic_acpi` (vGIC track)
- `emit_aic3_csrt` and `emit_vgic_acpi` are build-checked (not run, since
  they write a file rather than assert) to confirm the emitters still
  compile against the layout/table code

then repeats every run under Clang ASan/UBSan when `clang` is available.
No WDK is required.

## Provenance and license

Every `aic3_*` and `vgic_*` file carries its own `SPDX-License-Identifier:
MIT` header and the provenance comments from its originating WindowsASi
seam (ultimately the MIT-licensed m1n1 and `m1n1_windows-vgic-fixes`
sources, plus public ACPI 6.5 structure layouts for the MADT/GTDT/CSRT
envelopes). This `README.md` and `tests/run-host-tests.sh` are new glue,
also MIT. Nothing here is production-ready: it is the tested contract layer
a future real HAL extension needs, not that HAL extension.
