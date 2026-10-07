# Apple DART IOMMU and portable SART cores

The ARM64 KMDF driver targets only `ACPI\NTAS0011`, the T6020 port-0 Apple
DART (Device Address Resolution Table) IOMMU shared by the BCM4388 Wi-Fi and
Bluetooth PCI functions. This directory also carries portable SART (Secure
Address Range Table) cores consumed by the ANS/NVMe work; SART is a different
device and is not inferred from a second `NTAS0011` memory resource.

## Provenance

- **`AppleDartCore.c` / `.h`** — ported verbatim from the MIT-licensed m1n1
  driver `repos/m1n1/src/dart.c`. Models DART leaf-PTE encode/decode:
  `pte = FIELD_PREP(offset_mask, paddr >> 14) | pte_flags | extra_flags`,
  parameterized per hardware generation, because the **same physical
  address encodes to different PTE bits** depending on generation:
  - **T8020**: `offset_mask = bits[39:14]` (field shift 14)
  - **T6000 / T8110**: `offset_mask = bits[39:10]` (field shift 10)

  Which generation a given SoC's DART instance is is an ADT fact, not
  decided in this module — callers pass in `ntasi_dart_params_t8020` /
  `_t6000` / `_t8110`. Encode/decode reject a non-16-KiB-aligned or
  too-large physical address rather than silently truncating, and decode
  rejects a PTE with the valid bit clear.

- **`AppleDartRuntimeCore.c` / `.h`** — a bounded T8110 two-level page-table
  allocator for the PCIe wireless handoff. It installs one 16 KiB L2 table for
  a 32 MiB client aperture, performs contiguous first-fit allocation, encodes
  every leaf through `AppleDartCore`, and rejects unowned unmaps. An optional
  second L2 maps only physical page `0xffffc000` at IOVA page `0xffffc000`, so
  the APCIE MSI write to `0xfffff000` is translated while all neighboring
  entries remain invalid. That page never enters either client allocator.
  MMIO and TLB synchronization remain the responsibility of platform glue.

- **`AppleDartWirelessCore.c` / `.h`** — the shared T6020 BCM4388 ownership
  and accounting layer above that 32 MiB aperture. Wi-Fi RID `0x100` owns a
  guarded 24 MiB partition and Bluetooth RID `0x101` owns a guarded 8 MiB
  partition; both require SID 1. Caller-provided fixed storage tracks
  generation-safe client tokens and allocation handles through reserve,
  publish, quiesce/unmap, and invalidate-complete transitions. An IOVA stays
  unavailable after unmap until invalidation succeeds. Failed publication or
  invalidation retains its reservation, and pre-publication rollback is an
  explicit separate operation. The core performs no allocation, MMIO, or
  locking; callers must serialize all calls and the surrounding page-table
  lifecycle with one external exclusive lock.

- **`AppleDartT8110DomainCore.c` / `.h`** — a callback-backed, bounded SID-1
  installation sequencer for the T6020 PCIe DART. It validates the live T8110
  parameter/protection state, requires exact proof that both BCM4388 endpoint
  bus-master bits are clear, installs a caller-owned 16 KiB-aligned L1 TTBR,
  enables translation, and polls the `0x80` SID-1 TLB command with a strict
  iteration bound. Every post-write failure disables the stream, clears TCR
  and TTBR, barriers, and verifies the readable rollback state. The stream
  set/clear aliases are treated as write-only because the primary m1n1 and
  Linux implementations never use them as state registers.

- **`AppleDartWirelessHandoffCore.c` / `.h`** — decode/validation for the
  self-describing "wireless handoff ABI v2" descriptor m1n1 writes into the
  last 16 KiB page of the dynamically-allocated page-table carveout
  (`drivers/AppleDart/DART_HANDOFF.md` has the full field-by-
  field contract). Every field is checked -- signature, version, structure
  size, flags, SID, page shift, every geometry field, cross-checks against
  the independently-discovered DART register and page-table carveout
  physical bases, and the L1/MSI-L2/descriptor CRC32s (the exact
  bit-reversed CRC-32/ISO-HDLC algorithm m1n1 uses, ported byte-for-byte) --
  and the first failing field's specific status is returned so the caller
  can log the exact rejection reason. This module performs no MMIO and only
  reads memory the caller already mapped; it is how `AppleDart.c` discovers
  the carveout's physical base instead of hardcoding it.

- **`AppleSartCore.c` / `.h`** — ported verbatim from the MIT-licensed m1n1
  driver `repos/m1n1/src/sart.c`. SART sits in front of ANS/NVMe's RTKit
  coprocessor and gates which physical address ranges it may DMA into or
  out of: 16 independent (flags, physical address, size) allow-region
  entries, 4 KiB page granularity. Three hardware generations (v0/v2/v3)
  lay an entry out differently in registers (field widths for `CONFIG`,
  presence of a dedicated `SIZE` register on v3 only); `CONFIG`/`PADDR`
  share the same byte offsets on all three generations
  (`0x00 + 4*idx` / `0x40 + 4*idx`). Which generation, and the SART's MMIO
  base, are both ADT facts not decided here — callers pass in
  `ntasi_sart_params_v0` / `_v2` / `_v3`.

- **`AppleSartRuntimeCore.c` / `.h`** — the MMIO-backed allow-list lifecycle
  shared by ANS firmware and Windows integrations. Initialization scans all
  16 entries and protects nonzero boot-firmware entries. Allocation uses only
  free entries, publishes physical address/size before enabling flags, and
  removal revokes flags before clearing address state. Shutdown clears only
  entries owned by this runtime. The v0/v2/v3 behavior and exhaustion path are
  verified with fake MMIO under normal and sanitizer builds.

Both modules are **deliberately standalone**: neither includes or depends
on the other, or on any other seam (RTKit, AFK, etc.).

## Portable and host-tested vs. hardware-gated

**Portable and host-tested** (`AppleDartCore.c/h`,
`AppleDartRuntimeCore.c/h`, `AppleDartWirelessCore.c/h`,
`AppleDartT8110DomainCore.c/h`, `AppleDartWirelessHandoffCore.c/h`,
`AppleSartCore.c/h`, `AppleSartRuntimeCore.c/h`):
register/field-mask arithmetic (`GENMASK`), the three DART parameter sets
and three SART parameter sets, PTE/entry encode-decode round-trips per
generation, the per-generation size/range/alignment/flags/index rejections,
the register-offset formulas, protected firmware-entry discovery, safe MMIO
publication/revocation order, owned-entry cleanup, and capacity handling. No
ADT parsing or timing lives in the portable layer.

For J414s/T6020 internal wireless, the platform facts are now pinned from
Asahi's device tree and m1n1. PCI RIDs 0x100 (Wi-Fi) and 0x101 (Bluetooth)
are masked to stream ID 1 on the first PCIe DART, which is T8110-compatible
at physical address `0x594000000`. Both functions must therefore share one
page-table owner; independent per-driver TTBR programming would race.

**How the two physical ranges are discovered** (`AppleDart.c/h`,
`AppleDartAcpiDiscoveryCore.c/h`): DRT0 publishes **no `_CRS`** for them.
It cannot: the page-table carveout is loader-owned reserved DRAM (PEI
publishes it as an `EFI_RESOURCE_SYSTEM_MEMORY` resource HOB plus an
`EfiReservedMemoryType` allocation HOB), and Windows' root memory arbiter
builds its assignable ranges by subtracting exactly that class, so a device
asking for it is refused -- measured as `CM_PROB_NORMAL_CONFLICT` (code 12).
A refused descriptor fails the entire devnode; there is no partial grant.

Both ranges therefore arrive as integer methods on DRT0, which
`AppleDartEvtPrepareHardware` evaluates with `IOCTL_ACPI_EVAL_METHOD`
against its own PDO (`WdfIoTargetSendInternalIoctlSynchronously` to
`WdfDeviceGetIoTarget`) and maps with `MmMapIoSpaceEx`:

| Method | Meaning |
| --- | --- |
| `DRTB` / `DRTH` | T8110 register aperture base, and its bits 63:32 |
| `DRTL` | aperture length (`0x4000`) |
| `RSVB` / `RSVH` | this boot's m1n1 reservation base, and its bits 63:32 |
| `RSVS` | reservation size (`0x10000`) |

`DRTH`/`RSVH` exist because both bases are wider than 32 bits and
`ACPI_METHOD_ARGUMENT`'s integer union member is a `ULONG` in every
`acpiioct.h` layout; a high half always fits in 32 bits and therefore
survives truncation. They are optional -- an older firmware still starts
this driver if its ACPI returns 64-bit results intact, and if it does not,
the driver says so by name. A reservation base below 4 GiB is refused
outright: Apple silicon DRAM starts at `0x10000000000`, so such a value is a
truncation, not an address, and mapping it would alias OS-owned memory.

The aperture's base is checked against the source-pinned silicon constant
`0x594000000` (it is fixed on every J414s). The carveout's base is **never**
compared against a constant -- only against invariants that hold for every
boot (nonzero, exactly `0x10000`, 16-KiB aligned, above the 4-GiB floor, no
overflow, disjoint from the aperture). An earlier version of this driver
hardcoded that base at `0x10022000000`, which was the actual cause of the
wireless DART handoff never coming up; see
`drivers/AppleDart/DART_HANDOFF.md`.

The register aperture *would* be legitimate to publish in `_CRS` (genuine
MMIO outside DRAM, no overlap with PCI0's producer windows, no other
claimant), and if a later firmware does, this driver accepts it and requires
it to agree with `DRTB`/`DRTL` rather than silently preferring one channel.
An interrupt descriptor, or more than one memory descriptor, is always
refused.

Once both ranges are mapped, the driver performs a strictly read-only
adoption check in two stages:

1. **Discovery**: the self-describing wireless-handoff-ABI-v2 descriptor in
   the carveout's fourth 16-KiB page must validate completely
   (`AppleDartWirelessHandoffCore.c`) -- signature, version, every geometry
   field, cross-checks against both independently-discovered physical bases,
   and the L1/MSI-L2/descriptor CRC32s. Only a validated descriptor's
   carveout base is trusted as the real L1 physical address.
2. **Adoption**: T8110 parameters must match, the TLB command must be idle,
   SID-1 TCR must be translate-enabled, TTBR must encode the discovered L1
   exactly, and the first three 16-KiB pages' 6144 64-bit table slots must be
   zero except `L1[127]` and `MSI_L2[2047]`. The latter two entries must
   point exactly to the dedicated MSI L2 and physical `0xffffc000`. Even the
   future client-L2 storage (the carveout's third page) must still be zero;
   the fourth page is the descriptor and is validated separately in stage 1,
   not by this all-zero check.

Success sets `InventoryReady=TRUE`, `InheritedDomainReady=TRUE`, and
`WirelessHandoffReady=TRUE` while leaving `HardwareReady=FALSE`; the driver
still performs no register or table write. A missing or unevaluable DRT0
method, a reply this driver cannot read, a truncated or disagreeing
method pair, a misaligned or wrong-length carveout, any rejected descriptor
field, stale mappings, a disabled/wrong TTBR, a busy command, or any
unexpected PTE fails closed, each with a specific `KdPrintEx` diagnostic
naming the exact method or field and the exact reason. The returned
`NTSTATUS` is itself classified, so the failure class is visible in the
devnode's `problem_status` without a debug log: an ACPI transport failure
propagates the underlying status (e.g. `STATUS_OBJECT_NAME_NOT_FOUND` for a
method this firmware does not publish), an unreadable or self-contradictory
reply returns `STATUS_ACPI_INVALID_DATA`, a geometry/contract violation
returns `STATUS_DEVICE_CONFIGURATION_ERROR`, and a failed mapping returns
`STATUS_INSUFFICIENT_RESOURCES`.
The next hardware gate is proving this exact inherited state survives
m1n1 -> Mu -> Windows, then wiring the provider lock, endpoint bus-master
inventory, and client mapping ABI.

## The client request route (why a queue is not enough)

`AppleDartClientServer.c` serves exactly one request type,
`IRP_MJ_INTERNAL_DEVICE_CONTROL`, for exactly two kernel clients — Wi-Fi
(RID `0x100`) and Bluetooth (RID `0x101`), both through
`drivers/AppleBcmCommon/AppleBcmDartClient.c`. Registering
`EvtIoInternalDeviceControl` on a queue does **not** make WDF deliver anything
to it: a queue that is neither the device's default queue nor named by
`WdfDeviceConfigureRequestDispatching` is fed only by
`WdfRequestForwardToIoQueue`, and nothing forwards here.

From the 0.4.0.0–0.6.0.0 images that was exactly the state, and the symptom is
worth recognising on sight: **`ACPI\NTAS0011` reports ProblemCode 0 /
DevNodeStatus `0x0180000A` while every client acquire fails with
`STATUS_INVALID_DEVICE_REQUEST` (`0xC0000010`) and the provider's own
`RejectCount` stays 0.** WDF completed the IRPs before dispatch, so the
handler never ran and had nothing to reject.

0.7.0.0 makes the queue an explicit dispatch target for
`WdfRequestTypeDeviceControlInternal` rather than making it the default queue.
The reasoning is written out in full at the call site; in short, the explicit
call returns an NTSTATUS that can be checked and recorded, and it routes only
the one request type this provider has ever validated. The outcome is in the
start-telemetry record as `client_dispatch_marker` (`DSPQ`) plus
`client_dispatch_status`, and in `flags` as `INTERNAL_IOCTL_ROUTED`, so a
missing route is now a line in the offline report instead of an inference from
a zero counter.

## Open questions (carried over from both seams, not resolved here)

- **DART**: non-wireless instances still require their own hardware IDs and
  generation/base/SID discovery. J414s internal wireless is specifically
  T8110 at `0x594000000`, stream ID 1, as documented above.
- **SART**: the platform layer still discovers the compatible and MMIO base.
  Current Asahi mappings are T8015→v0, T8103→v2, and T6000 plus all newer
  fallback compatibles→v3. The
  `flags_allow` enforcement at the encode boundary is a deliberate
  strengthening over m1n1's raw `sartN_set_entry()`, which does not itself
  re-validate flags (see `AppleSartCore.c` and the original seam's README
  for the full reasoning).

## Running the host tests

```sh
tests/run-host-tests.sh
```

Builds and runs the DART codec/runtime/shared-wireless and SART codec/runtime suites
with `-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`, then repeats
all under Clang ASan/UBSan when `clang` is available. The portable modules
compile clean under the full flag set including
`-Wconversion` — no fallback was needed.

## Status

The KMDF `.vcxproj` compiles the shared wireless ownership core, T8110 domain
sequencer, and inherited-table validator. The WDF boundary remains read-only;
portable validation has normal and ASan/UBSan host coverage. A signed
AppleDart package is still required before a production-ID wireless run.
