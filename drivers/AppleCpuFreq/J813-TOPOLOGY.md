# Read-only J813 processor identity snapshot

## Integration failure model

The topology slice is rebased onto the reviewed bounded OPP correction
`e0d8e8275699f4b001d771d1f3132ceed4607cf4`. Integration must retain both
independent fixtures: the measured public E1–2/P1–10 ladder and the captured
Windows MADT. A merged runner that drops either fixture, changes argument
ordering, skips either lifecycle, or leaves client argv/fault state behind can
silently lose coverage. Run both complete scenarios in one process, retain
their source hashes and JSON outputs, and re-run the full native ARM64 build.
The topology package version is 0.2.0.3. The new IOCTL remains read-only; it
adds no policy registration, state transitions, or expansion of admitted OPPs.

## Failure model, recorded before implementation

The next diagnostic must establish Windows logical-processor to architectural
MPIDR to live MADT UID identity. It must not classify processors by Windows
index, callback execution order, device-instance suffix, PPTT position or
GICC/Windows efficiency class. The retained Windows MADT has inverted E/P
classes, so class-based classification would hide the actual mapping problem.

- Wrong execution CPU: enumerate active Windows processor numbers, pin passive
  execution to one explicit group/number at a time, verify current processor
  identity before and after reading MPIDR, and reject failed migration.
- Affinity leak: pair every successful call to KeSetSystemGroupAffinityThread
  with KeRevertToUserGroupAffinityThread, including all mismatch/error paths.
  Restore its returned opaque previous-affinity value, not a reconstructed mask.
- Changing membership: bound the supported J813 set to ten processors, retain
  the before/after active number sets, and reject missing, duplicate or changed
  indices, group/number pairs or normalized MPIDRs. Return no partial result.
- False physical identity: retain raw MPIDR but join only its affinity bits
  (0x000000ff00ffffff). Aura initializes VMPIDR_EL2 from that physical CPU's
  MPIDR_EL1 for both bootstrap and secondary CPUs (src/hv/hv.c:254,309).
  Windows PSCI code explicitly accounts for Aff2=1 on P cores; ADT reg alone
  omits that bit. This is a source contract, to be checked by live execution.
- Firmware mismatch: the native client reads the live APIC table using
  GetSystemFirmwareTable, bounds it to 4096 bytes, validates signature, declared
  length, checksum and every subtable boundary, then requires ten enabled GICC
  entries with unique MPIDRs/UIDs matching the J813 map. Join by normalized
  MPIDR, never ordinal. Retain the actual MADT bytes in JSON for host hashing.
- Malformed ABI/output: reject nonzero input, short replies/buffers, incorrect
  version/size/count, reserved fields, duplicates and unjoined entries. No
  misleading partial topology JSON may be emitted after an error.
- Hidden frequency access: the snapshot path reads architectural MPIDR only.
  It must make zero CPU MMIO reads/writes and must not call the existing query
  or set IOCTL as a side effect. The CLI opens read-only access for topology.
- Isolation: new IOCTL is additive; existing query/set ABI and conservative
  frequency ceiling stay unchanged. No PEP registration, performance state,
  thermal state, guest boot profile, debugger or firmware changes.

## Repeatable integration evidence

Extend the existing production DeviceAdd-to-IOCTL-to-native-client lifecycle
replay before implementing the new path. Use the retained 884-byte Windows
MADT (SHA256 47382dbf9f4a9d0dc94f7779e6501e572a3f6108418c696cb7ff60fb12995892)
and deliberately non-ordinal simulated logical CPU order. Exercise actual
snapshot/client code with affinity restoration and zero MMIO assertions; reject
failed migration, membership changes, duplicated processor/MPIDR entries,
short/invalid replies and malformed/checksum/duplicate/disabled/unmatched MADTs.
An intentionally misleading efficiency class must not change the identity join.
Retain source hashes, trace, ASan/UBSan receipt and a full ARM64 native build.
These artifacts qualify implementation behavior only; root must execute the
signed candidate and match its report to the exact running boot/MADT later.

## Follow-on PEP integration boundary

This slice makes affinity-bound manual measurements possible. It does not yet
bind a PEP's opaque DeviceId/KernelHandle/DeviceHandle to a processor: PPM
capability queries have no documented target-CPU affinity, and PERF_SET can
arrive on another CPU. A boot-lifetime PEP owner needs observed registration
identities and a separate validated association, before advertising support.

Use two shared domains, one per admitted E/P controller, not ten independent
writers. Proposed SW_ANY coordination, one short per-domain lock and one owner
must exclude the manual SET path. Hardware submission and subsequent busy/
readback health checks are distinct states; a monitor may run asynchronously,
but PEP_WORK_COMPLETE_PERF_STATE is a DPM component interface and is not a PPM
transition completion. Never fabricate a pending/completion cookie or interpret
callback TRUE as proof that hardware reached the requested frequency.

The proposed owner states are Disabled, Ready, CommandSubmitted and Quarantined,
with generation-tagged internal work. A timeout, contradictory readback or
ownership loss quarantines the domain and invalidates queued work; it performs
no reset/retry/fallback write. A stale completion cannot release quarantine.
After DEVICE_STARTED, documented GUID_PPM_PERF_CONSTRAINT_CHANGE power-control
work can ask Windows to re-query limits. It cannot establish an unknown physical
frequency or create a safe guaranteed limit. Limit-reason flags must reflect
actual observed causes, not invented thermal/power telemetry.

Before enabling policy, root must qualify transition latency/overhead, usable
low-state bounds and fault handling, and provide truthful sustainable/common
performance units and thermal limits. Linux's driver uses a shared CPU mask,
OPP level IDs and a command submission after bounded pre-busy checking; that
reference does not supply Windows processor identities, a Windows asynchronous
completion contract or J813 thermal qualification. No unrestricted governor or
higher OPP can be justified by this source-only work.

Primary references:

- [KeSetSystemGroupAffinityThread](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kesetsystemgroupaffinitythread)
- [KeRevertToUserGroupAffinityThread](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kereverttousergroupaffinitythread)
- [KeGetCurrentProcessorNumberEx](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kegetcurrentprocessornumberex)
- [PPM notifications](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/ppm-notifications)
- [PPM domain information](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/pepfx/ns-pepfx-_pep_ppm_query_domain_info)
- [PPM power-control work](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/ppm-power-control-codes)
- [Public Linux Apple cpufreq source, pinned](https://github.com/torvalds/linux/blob/391b4b1d5476a39058bdd24d9c69430386f79659/drivers/cpufreq/apple-soc-cpufreq.c)

## Physical Windows result

Driver 0.2.0.3 installed without reboot as `oem4.inf`, starts with Code 0, and matches the verified signed SYS hash. The live command returned all ten unique Windows identities and joined them to the actual 884-byte MADT. Group 0 processors 1–6 map to E MPIDRs 0–5; processors 0, 7, 8, 9 map to P MPIDRs 0x10100–0x10103. This agrees with the independent fixed-work response to each cluster change in the parent CPU qualification.

Queries immediately before and after topology are identical: E2/P10 with raw commands 4194562/4194570, no faults and no SET. Current MADT efficiency labels remain reversed and were ignored; the separate firmware correction needs its own boot validation. See [the physical receipt](../../docs/validation/j813-cpu-topology-windows-20261106.json) for complete identities, raw MADT, hashes and reproduction instructions. Automatic PEP policy is not enabled.
