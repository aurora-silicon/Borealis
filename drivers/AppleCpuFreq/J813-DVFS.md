# J813 CPU DVFS integration

## Failure model before implementation

The current driver maps one unidentified MMIO resource and always returns NOT_IMPLEMENTED for a state change. J813 needs two explicitly identified cluster controllers and firmware performance levels, not a fabricated MHz counter. The next slice provides real bounded command transactions and a diagnostic Windows control interface; it does not register a PEP or claim automatic Windows power policy.

The public register reference is Linux commit `33bec4016c466985bfbb5ff4c2089fcab8242dcf`, `drivers/cpufreq/apple-soc-cpufreq.c`, alongside the existing MIT m1n1-derived field helpers. The retained J813 ADT supplies frequency-only SRAM arrays, not command numbering. The public J813 Linux qualification at commit `0abc47f7ebe2fcedaaf9c2eb06aaf283fdb4362c` independently timed the bounded command ladder: state 1 is 300 MHz and the arrays start at state 2. See `J813-OPP-MAPPING.md` and the validation JSON for exact source hashes. Linux requests firmware performance levels; SMC owns voltage. T8142 uses only PS1 bits 4:0, SET 25 and BUSY 31. Its status-register frequency layout is not established, so readback means commanded frequency only. Only qualified E1–2/P1–10 are exposed; higher SRAM entries are retained as raw evidence but not admitted.

Failures to cover before production edits:

- Wrong chip/resource shape, duplicate/swapped/truncated/extra resources, partial mapping failure or I/O before admission must not write any register. The new explicit ACPI AURA8142 contract requires exactly the E and P control pages at0x210e20000 and0x211e20000, each0x1000 bytes. Matching Mu publication is developed separately; CPU ordinal mapping remains required for automatic policy.
- State0, unknown levels, invalid cluster indices, malformed ABI sizes/versions and reserved fields must be rejected before MMIO writes. User control is restricted to administrators/system.
- Busy hardware must be polled with a fixed 2 us/400 us bound, including a frozen-counter case; no unbounded spin is allowed. Preserve all unrelated command bits and never write the older PS2 field on T8142.
- A write that times out or does not echo the requested level must not report success and must latch that cluster unavailable until the next hardware admission. Pre-write busy rejection must perform no write.
- A supported command is not a measured clock transition. Reports must explicitly mark commanded-only frequency and retain raw before/after registers and polling counts for hardware verification.
- No full-boost policy is established for this fanless platform without SMC thermal integration. The initial allowed frequency ceiling is the lower of the admitted boot level and conservative handoff ceiling (E972MHz, P3516MHz). Compare frequencies, not numeric level ordering. No initialization, query, power-down or removal path changes frequency automatically.
- Power exit/removal must block later requests and unmap every mapped page. Repeated preparation and failures cannot leave stale state, stale ceiling or mapped resources.
- Buffered IOCTL input/output may alias; validate/copy the complete input before constructing a response. Short output buffers must never cause a frequency change.

Validation uses a production-driver lifecycle replay with substituted WDF/OS/MMIO services, persisted transaction traces and hashes, plus an actual ARM64 WDK-header compile/link. It must exercise device creation/security, resource admission, D0 lifecycle, query/set, timeout/error cleanup and removal. A separate physical test is required to show frequency-dependent execution rate and thermal behavior; neither a build nor commanded readback proves actual MHz.

## Windows control tool failure model (before implementation)

The native control tool must require an explicit `set <cluster> <level>` command; no arguments only queries. It must refuse missing/multiple interfaces, malformed numbers, short or mismatched ABI replies, faulted clusters, invalid levels and requests above the reported ceiling. It records the query before and after a successful request, including raw command values. A failed DeviceIoControl is an error, never success or an automatic retry; the tool closes its handles. It does not install drivers, change BCD, register a PEP or claim that an echoed command proves an execution-rate change. Actual Windows execution of the tool and affinity-bound workload measurements remain hardware qualification.

## Provenance and ownership audit

The [public Linux CPU controller driver](https://github.com/aurora-silicon/linux/blob/33bec4016c466985bfbb5ff4c2089fcab8242dcf/drivers/cpufreq/apple-soc-cpufreq.c) establishes T8142's single PS1 field, SET/BUSY bits and command-state readback. Its GPL implementation is not copied. The existing MIT m1n1-derived bit helpers are reused. The new WDF lifecycle and client code are independent MIT implementations.

The frequency data comes from the device's retained PMGR ADT, with its source hash and extracted entries in [the OPP observation](../../docs/validation/j813-cpu-opp-20261106.json). These are firmware table values, not measured execution rates. The older public DTS at the register-reference revision is not the command-numbering authority. The separately pinned measured J813 qualification establishes the 300 MHz floor and the admitted SRAM-to-command mapping. An earlier documentation link pointed into the private `linux-aurora` repository; it was not public provenance and has been replaced by the independently verified public register reference and hardware observation.

The live ADT table shape is `/arm-io/pmgr` properties `voltage-states1-sram` (64 bytes, eight entries) and `voltage-states5-sram` (152 bytes, nineteen entries). Each entry is `{little-endian u32 kHz, little-endian u32 mV}`. SRAM entry zero maps to hardware state two; hardware state one is the separately measured 300 MHz floor. The firmware owner must validate frequencies before publishing this version of the device; the driver never modifies voltage values.

Aura's T8142 CPU initialization and startup fixup are writers. `P_CPUFREQ_INIT` also reaches that initializer from the proxy and must be blocked after ownership transfer, including guest debug pauses. The currently separate generic set proxy rejects T8142, but must also remain blocked as its implementation evolves. No periodic HV CPU-frequency writer was found. The handoff owner must retain its exclusion until the guest is completely drained; simply preventing concurrent host allocation does not establish register ownership.

## Automatic Windows PEP integration remains separate

The manual interface is not registered with PoFx. Microsoft's [PPM notification contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/ppm-notifications) calls `PEP_NOTIFY_PPM_PERF_SET` at DISPATCH_LEVEL and can call it on a different processor. The current passive wait lock and bounded polling path cannot be used as that callback. [PoFxRegisterPlugin](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/pep_x/nf-pep_x-pofxregisterplugin) cannot unregister or register twice; a removable KMDF device cannot safely own those callbacks.

The next production slice must establish a boot-lifetime PEP owner before processor registration, bind actual Windows processor device handles and MPIDRs to the two shared E/P performance domains, and implement query-capability/discrete-state/constraint notifications. [Domain information](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/pepfx/ns-pepfx-_pep_ppm_query_domain_info) must express shared software coordination, with one request for each cluster and a dispatch-safe request/completion mechanism. Automatic and manual writers must share a single owner or exclude each other. Neither idle-state support nor a fake successful PERF_SET should be advertised.

Heterogeneous performance values also require a common performance scale, not raw MHz reused across unlike E/P cores. Until workload measurements, transition latency and SMC thermal constraints are established, the safe automatic policy envelope is unresolved. Implementing these contracts requires a separate failure model for permanent callback lifetime, processor enumeration/hotplug, shared-domain concurrency, thermal reduction and failed transitions; it is not an INF start-type change.

Replay failures must also leave evidence: compiler errors, assertion aborts, partial JSON output and subprocess timeouts retain raw output plus a non-passing receipt. A truncated trace cannot be interpreted as completion.

Independent review identified a control-client evidence failure: Win32 `WriteFile` may fail or complete only part of a JSON record. A failed before-record must prevent the SET IOCTL; a failed post-write record must force nonzero process status without retrying the command. The replay will exercise the actual native client through its DeviceIoControl boundary into the production driver, including short writes and output failure before/after mutation.

## Recorded source/build validation

The production driver/client lifecycle replay passes 24 scenarios under ASan/UBSan, with all MMIO transactions and hashes retained in its receipt. The client partial-output regression failed against the prior production implementation before the output-latch fix. Both the ARM64 KMDF driver and native Windows client compile and link with warnings treated as errors. The driver disassembly uses a 64-bit load/store at the narrowed controller page's offset 0x20 and the WDK register-access barriers.

The initial 24-case replay was extended to 71 lifecycle scenarios for captured Windows resource metadata and the corrected bounded OPP ladder. Physical Windows admission and manual-transition evidence is recorded below. Automatic policy, thermal behavior, suspend/resume and long-running power management remain unqualified.


## Captured Windows resource-admission failure (2026-11-06)

Failure model recorded before the resource-loop change: the real J813 device
returned Code 10 / STATUS_DEVICE_CONFIGURATION_ERROR before any frequency
write. Its captured CM_RESOURCE_LIST contains four entries: two exact exclusive
read/write, noncacheable 4 KiB Memory resources at 0x210e20000 and 0x211e20000,
interleaved with two CmResourceTypeDevicePrivate entries. The old callback
rejects the list solely because its total descriptor count is not two.
The sanitized, hash-bound capture is
`tests/e2e/cpufreq-wdf/j813-resource-map.json`.

The intended boundary is two unique admitted MMIO pages, with at most eight
total descriptors. Device-private entries are opaque bus metadata: skip them,
without using their flags or payload as a driver contract. A Microsoft KMDF
sample likewise excludes private entries when counting hardware resources:
[nic_init.c at cc4d9c5396db0c2f4c4cd9800f640624e5a0ac56](https://github.com/microsoft/Windows-driver-samples/blob/cc4d9c5396db0c2f4c4cd9800f640624e5a0ac56/general/pcidrv/kmdf/HW/nic_init.c#L608).

Replay requirements and failure cases:

- Decode the actual captured bytes into the existing production DeviceAdd,
  PrepareHardware, D0, query IOCTL and removal replay. The old driver must fail
  that capture; the corrected driver must map exactly two pages and perform no
  frequency writes during admission/query.
- Accept reordered descriptors and opaque private payload/flag changes, including
  the eight-descriptor bound. Do not require the observed private payload shape.
- Reject no descriptors, one descriptor and more than eight descriptors before
  walking the list. Reject missing/duplicate/extra memory pages, wrong base or
  length, shared or non-read/write memory, and every non-memory kind except
  DevicePrivate. Each rejection must happen before map/read/write operations.
- Preserve existing lifecycle, timeout, map-failure cleanup, readback, ceiling,
  IOCTL and real client-to-driver replay coverage. These are host replays with
  OS/MMIO substitutes; actual Windows driver restart remains root-owned E2E.
- Rebuild ARM64 against the actual WDK, keep native subsystem 10.0, and bump INF
  DriverVer to 0.2.0.1 so the signed replacement can be selected deterministically.

## Physical Windows qualification (2026-11-06)

Version 0.2.0.2 was signed with the existing WDK test certificate, verified by
Windows catalog membership and embedded-signature APIs, and installed as
`oem3.inf` without a reboot. AURA8142 started with Code 0; AppleCpuFreq remained
Running. The installed SYS hash was checked against the exact staged package.

On the same Aura -> Mu -> NVMe Windows boot, four explicit requests completed:
P10 -> P1 -> P10 and E2 -> E1 -> E2. Each returned before/set/after records with
no fault flag. Both original raw command registers were restored exactly.
The fixed-work, processor-affinitized workload slowed in the corresponding
logical processor group and returned near baseline after restoration. This
shows state-dependent execution rate; it does not independently measure MHz,
identify physical cores or qualify thermal behavior.

The [sanitized physical receipt](../../docs/validation/j813-cpu-windows-20261106.json)
contains package/source hashes, raw transition records, all workload samples,
response hashes and limitations. The exact workload is retained as
`tests/e2e/cpufreq-windows-workload.ps1`. Reproduce only on the admitted J813
firmware handoff: query and retain the original levels; record the workload;
explicitly lower one cluster; verify a successful complete transition; record
the workload again; explicitly restore its original admitted level; record
query and workload again. Repeat separately for the other cluster. Run each
workload in a fresh PowerShell process and retain its JSON. Check `Ok`, native
client exit codes and every before/set/after record. Stop on uncertain command
completion rather than repeating a SET.

Automatic PEP policy, thermal limits, suspend/resume and long-term reliability
remain separate qualification work. The earlier 0.2.0.1 raw responses retained
in local evidence used incorrect MHz labels; their state numbers and the
300 MHz floor correction are documented separately.
