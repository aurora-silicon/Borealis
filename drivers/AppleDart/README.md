# Apple DART IOMMU driver and portable SART cores

ARM64 KMDF driver for Apple DART ownership plus portable DART/SART codecs and
runtime planners. The currently published device (`ACPI\NTAS0011`) represents
the PCIe DART shared by the target's Wi-Fi and Bluetooth functions.

## Status

- DART PTE codecs support T8020, T6000, and T8110 parameter sets.
- SART entry/runtime cores support v0, v2, and v3 layouts.
- The current wireless handoff validates and adopts the inherited T8110 SID-1
  domain without replacing live page tables.
- The kernel client server routes internal IOCTLs for Wi-Fi and Bluetooth and
  allocates from guarded, ownership-tracked partitions.
- Portable codecs, allocators, ownership transitions, handoff validation, and
  rollback paths are host-tested.

## Safety and discovery

Generation, MMIO, stream IDs, and resource geometry are platform data. Generic
code never infers them from a product name. The current target descriptor and
handoff provide the register aperture and dynamically allocated page-table
carveout; no DRAM base is hardcoded.

Adoption validates descriptor signatures, sizes, CRCs, TTBR/TCR state, table
contents, MSI mapping, alignment, and disjoint ranges before publishing a
client interface. Unexpected mappings or state fail closed. Unmapped IOVA is
not reused until invalidation completes.

## Layout

- `AppleDart.c`, `.h`, `.inx`: KMDF resource discovery and inherited-domain
  adoption.
- `AppleDartClientServer.c`, `AppleDartClientTableCore.c`: kernel client ABI
  and ownership.
- `AppleDart*Core.c`: generation codecs, tables, handoff, and runtime policy.
- `AppleSartCore.c`, `AppleSartRuntimeCore.c`: independent SART components.
- `DART_HANDOFF.md`: the versioned loader-to-Windows handoff ABI.
- `tests/`: normal and sanitizer coverage for portable components.

## Build and test

```sh
drivers/AppleDart/tests/run-host-tests.sh
tools/driver build dart
tools/driver package dart
tools/driver verify dart
```

The DART and SART cores are MIT-derived from m1n1; detailed provenance remains
in the source headers and `DART_HANDOFF.md`.
