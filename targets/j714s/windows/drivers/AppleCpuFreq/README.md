# Apple CPU Frequency Scaling Driver (AppleCpuFreq)

ARM64 KMDF scaffold for `ACPI\NTAS0031`, the Apple SoC CPU cluster
dynamic-voltage-and-frequency-scaling (DVFS) device. It follows the shape set
by `AppleSpiHid`/`AppleSpi3Diag`: an m1n1-derived, host-tested portable core
module (`AppleCpuFreqCore.c/.h`) plus a thin, explicitly-stubbed KMDF
integration layer (`AppleCpuFreq.c/.h`).

## What is ported and tested

`AppleCpuFreqCore.c/.h` is the WindowsASi `apple-cpufreq-core` seam, carried
over essentially verbatim (same function names, same constants, same MIT
SPDX header and m1n1 provenance comments — only the file names and the
`#include` changed). It models Apple's CPU cluster DVFS register, ported from
the MIT-licensed m1n1 driver (`repos/m1n1/src/cpufreq.c`):

- One 64-bit `CLUSTER_PSTATE` register per CPU cluster, offset `0x20020` from
  that cluster's MMIO base, and every bitfield of it (`BUSY`, `SET`,
  `M1_APSC_DIS`/`M2_APSC_DIS`, `UNK_M1`/`UNK_M2`, `DESIRED1`, `DESIRED2`,
  `DESIRED1_S5L8960X`, `APSC_BUSY`, `FIXED_FREQ_PLL_RECLOCK`), transcribed
  verbatim from `cpufreq.c:10-22`.
- The three P-state encode/decode shapes `set_pstate()`/
  `pstate_reg_to_pstate()` use across chip generations (`GEN_S5L8960X`,
  `GEN_DUAL`, `GEN_SINGLE`) — see `AppleCpuFreqCore.h` for the full
  chip-generation table.
- `ntasi_cpufreq_pstate_encode()` — the exact register value a P-state switch
  writes, with bounds rejection (hardware field-width overflow, and an
  optional ADT-supplied `table_size` bound) instead of silent truncation.
- `ntasi_cpufreq_pstate_decode()`, `ntasi_cpufreq_pstate_needs_switch()`,
  `ntasi_cpufreq_pstate_busy()`, `ntasi_cpufreq_apsc_busy()`.
- Cluster base-address arithmetic (`origin + index * stride`), with the
  stride left as a parameter because it is chip-specific (m1n1's own static
  tables use different strides for different chips — see the header comment).

**Not modeled, because `cpufreq.c` itself doesn't do it:** any Hz-to-pstate
table, any tick/clock-based timeout arithmetic beyond the pinned
`CLUSTER_SWITCH_TIMEOUT = 400` constant, the `cpu-apsc`/`ppt-thrtl` feature
toggle table, or T6050 (M5 Pro) cluster base addresses / chip-generation
grouping — T6050 is not yet a named `chip_id` case in `cpufreq.c`, so which of
the three encode/decode shapes applies to it is inferred from the M2-onward
pattern (`GEN_SINGLE`), not read out of the source. See the header comment
block in `AppleCpuFreqCore.h` for the full provenance discussion, including
the GPL `apple-soc-cpufreq.c` cross-check (read only for behavioral
confirmation of field widths — no code copied from it).

Run the host tests with:

```sh
sh tests/run-host-tests.sh
```

The runner builds `AppleCpuFreqCore.c` + `tests/AppleCpuFreqCoreTests.c` with
strict warnings (`-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`) via
`cc`, then repeats under Clang ASan/UBSan when `clang` is available. This is
the acceptance gate for this driver.

## What is a stub (KMDF integration layer)

`AppleCpuFreq.c/.h` is new glue code (MIT, not ported) modeled on
`AppleSpi3Diag.c`'s `DriverEntry`/`EvtDeviceAdd`/`EvtDevicePrepareHardware`/
`EvtDeviceReleaseHardware` shape. It is intentionally minimal and honest about
what it does not know yet:

- `AppleCpuFreqEvtPrepareHardware` maps the first `CmResourceTypeMemory`
  resource the PnP manager hands it, purely to prove a device is present. It
  does **not** know how many memory resources `ACPI\NTAS0031`'s real `_CRS`
  will expose (one per CPU cluster, going by the ADT-derived layout the core
  module describes) or which region is which cluster — that is marked
  `// NEEDS-HARDWARE:` in the source.
- `Context->Params` (which of `ntasi_cpufreq_params_s5l8960x/_dual/_single`
  applies) is left `NULL`. Setting it requires a chip-identification path
  (ADT `compatible`/ACPI `_HID`-adjacent `_DSD`, or similar) that does not
  exist yet — also `// NEEDS-HARDWARE:`.
- `AppleCpuFreqSetClusterPState()`, the entry point that would actually build
  and write a `CLUSTER_PSTATE` value via the ported core logic, returns
  `STATUS_NOT_IMPLEMENTED` rather than performing a real MMIO read/write. No
  register offset, cluster base, or chip-generation value is guessed.

The `.inx` declares `Class = System`, enumerates on `ACPI\NTAS0031`, and does
not install a lower filter (unlike `AppleSpi3Diag`, which needs `vhf` for
HID) — this driver has no VHF dependency, so `AppleCpuFreq.vcxproj` does not
link `vhfkm.lib`.

**The `.vcxproj`/KMDF build is unverified on this macOS host** — there is no
WDK here to build it against. That is expected per `_SCAFFOLD_SPEC.md`;
`sh tests/run-host-tests.sh` passing is this driver's acceptance gate, not a
successful `msbuild.exe` run. From a Visual Studio Developer Command Prompt
with the Windows 11 WDK installed:

```text
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

## Provenance and license

`AppleCpuFreqCore.c/.h` is ported from the MIT-licensed m1n1 driver
(`repos/m1n1/src/cpufreq.c`), via the WindowsASi `apple-cpufreq-core` seam.
The KMDF integration layer (`AppleCpuFreq.c/.h`), `.inx`, `.vcxproj`, and
build script are new glue code, also MIT. No GPL Linux source is copied into
this driver.
