# J813 CPU frequency control

`AppleCpuFreq` is an ARM64 KMDF driver for the opt-in `ACPI\AURA8142` J813/T8142 device. It performs real, bounded 64-bit requests to the two shared CPU cluster controllers. It replaces the former `NTAS0031` scaffold that mapped one unidentified resource and returned `STATUS_NOT_IMPLEMENTED`.

This is a diagnostic DVFS interface, not an automatic Windows PEP. There is no CPU boost policy or measured-MHz claim. A command echo only establishes the requested firmware level; physical execution-rate and thermal measurements are still required before hardware qualification or merge.

## Firmware ownership contract

Firmware must validate J813 identity and the exact observed firmware OPP table, finish its own CPU initialization, and exclusively hand both controllers to Windows. The resources are exactly two exclusive read/write, noncached 4 KiB memory pages at `0x210e20000` (E) and `0x211e20000` (P). The driver identifies resources by address, so their order does not matter. Extra, truncated, duplicated, shared, or unrecognized resources fail before any MMIO mapping. There is no fallback match for other Apple chips.

The command is at offset `0x20` within each page. T8142 uses PS1 bits 4:0, SET bit 25, and BUSY bit 31. Requests preserve all other bits, including the older PS2 field. Each busy wait permits 200 two-microsecond stalls and 201 reads; a set can perform one wait before and one after its write. A post-write timeout or failed echo blocks further commands to that cluster until a fresh D0 admission. Bus-abort recovery is not provided: the firmware handoff must admit live registers.

At D0 entry the driver reads each qualified boot level and imposes a ceiling equal to the lower of that level's frequency and E 972 MHz / P 3516 MHz (states 2 and 10). Initialization, query, D0 exit and removal never change frequency. Re-admission at a lower state does not automatically restore a higher ceiling. The public J813 Linux qualification establishes state 1 as a 300 MHz floor before the SRAM table; this driver exposes only its bounded 2 E and 10 P states. Unknown boot states are rejected without writes. SMC retains voltage, PLL and thermal ownership. See [the mapping correction](J813-OPP-MAPPING.md) and its pinned source evidence.

The control interface allows only administrators and SYSTEM. Its power-managed sequential queue runs at passive level; a device lock serializes the queue with mapping and power callbacks. `AppleCpuFreqIoctl.h` defines fixed-size versioned buffered messages. Cluster IDs name shared E/P controllers, not Windows logical processor indices. A short output buffer cannot trigger a write.

## Build and validation

From the repository root on the existing macOS cross toolchain:

```sh
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace tools/driver build cpu-freq
python3 tests/e2e/cpufreq-driver.py --out build/cpufreq-replay-new
```

The build uses the existing Microsoft WDK/SDK 26100.6584 packages and KMDF 1.33. It compiles and links the actual ARM64 driver and `cpufreq-control.exe`. It does not sign or install them. `SHA256SUMS.txt` binds the resulting SYS, PDB, INF and client. A normal Windows WDK build is also available through `Build-Arm64.ps1` / `AppleCpuFreq.vcxproj`; the native client is built by the macOS script.

The lifecycle replay compiles actual `AppleCpuFreq.c` and `AppleCpuFreqCore.c` with substituted WDF/OS/MMIO services under ASan/UBSan. It runs DeviceAdd, resource admission, D0, buffered IOCTLs, timeout/error paths and removal, then drives the real native client through DeviceIoControl into the driver with substituted Win32 services; its trace records every 64-bit MMIO read/write and its receipt hashes source, compiler command and artifacts. Client cases cover complete/partial output and failures before and after mutation. This proves behavior in the stated model, not Windows PnP timing, real register access or physical frequency changes. The older field-helper tests remain supplemental coverage for other generations and are not this driver's acceptance gate.

## Explicit Windows use

After the separately reviewed firmware device and driver package are deployed, run an elevated command prompt:

```text
cpufreq-control.exe > query-before.jsonl
cpufreq-control.exe set 0 1 > e-level1.jsonl
cpufreq-control.exe set 0 2 > e-level2.jsonl
cpufreq-control.exe set 1 9 > p-level9.jsonl
cpufreq-control.exe set 1 10 > p-level10.jsonl
```

Each set must fit the reported ceiling. No arguments only queries. The tool refuses multiple interfaces, validates the reply ABI and emits before/set/after records; a failed request exits nonzero without retry. Incomplete output is retried only for the unwritten suffix; an output error before SET prevents mutation, and an error after SET forces nonzero exit. It does not install anything or automatically restore a state. Keep the executable/package hashes with these logs. Test a fixed workload pinned to a separately established processor-to-cluster mapping at two admitted levels, record elapsed time and temperatures, then explicitly return to an admitted prior level. Task Manager's frequency display and command echo alone are insufficient evidence.

See [J813-DVFS.md](J813-DVFS.md) for the failure model, public source references and the remaining PEP integration requirements.

Physical Windows evidence for driver 0.2.0.2, including both cluster roundtrips and the repeatable workload artifact, is linked in [J813-DVFS.md](J813-DVFS.md#physical-windows-qualification-2026-11-06). Automatic scaling is not enabled.
