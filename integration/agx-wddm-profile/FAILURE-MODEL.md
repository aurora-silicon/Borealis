# J813 profile and address-space integration

This failure model precedes implementation. This slice selects a requested
diagnostic profile, supplies the real WDK capability boundary, constructs the
device VM reservation, and reads command buffers through the existing UAT
walker. It does not start G17 firmware or claim accelerated Windows operation.

Failures to exercise in the production-code ARM64 replay:

1. An absent selector changes G14 geometry, reservation, identity, or full-mode
   permission. Unknown, malformed, or unreadable explicit selectors silently
   choose a usable backend. A J813 selector authorizes G14 hardware callbacks.
2. A profile changes while an adapter or retained hardware owns memory.
   Requested J813 identity is presented as a measured chip/revision.
3. J813 still reports three root bits, aliases root entry 63 to entry 7, selects
   the upper TTBR, or truncates an address above the old 39-bit boundary.
4. A 42-bit physical limit is checked only for payloads, allowing an out-of-range
   root/table read first. Overflow or a range crossing the limit reaches a reader.
5. The M5 private arena is placed at the old G14 top-of-VA reservation. The
   command reader accepts that private arena, its boundary-crossing ranges,
   the two final reserved pages, or the upper canonical address space.
6. A failed UAT lookup or read is treated as a successful command. The command
   header and declared length are not checked after translation.
7. A profile-aware API exists but the native capability, device-creation, or
   command-fetch call site continues to use the G14-only path.

The replay compiles actual WDK structures and production C, runs on QEMU TCG,
and records source/header hashes, commands, the PE/image hashes and assertions.
Its UAT transcript has a real three-level table with separate root entries 7
and 63 and distinct payloads; it does not replace the walker with a mock result.
Only registry and bounded physical-memory callbacks are modeled. A separate
complete ARM64 driver build checks all native call sites.

Public source inputs are Linux commit
`e50ba38b24140fc0751b811ea093c8f843bcec76`, files
`drivers/gpu/drm/asahi/{pgtable.rs,m5/drm.rs,m5/vm_layout.rs}`, and Mesa
`3d7e4883c9f34189a067fab8691b31d11fabc5cd`, `src/asahi/lib/agx_m5_va.h`.
They establish
16 KiB pages, three levels, 42-bit IAS/OAS, user end `(1<<42)-0x8000`, and the
M5 default private arena `[0x1000000000,0x1800000000)`. The last value is a
driver policy, not a hardware register; only its first 4 GiB is the compact
aperture. Linux's G17 firmware lifecycle retains
owners until reboot where halt is unqualified; this change must not reinterpret
that limitation as successful WDDM reset, preemption, or removal.

No firmware blobs, private captures, device access, INF changes, or install
steps belong to this replay. Full J813 startup remains rejected before the
hardware lifecycle. The selector is not a trusted device-identity provider.

Review-found failure before correction: admitting Linux's variable private
reservation while the command reader excludes only the fixed default permits
reads from an extended private arena. This slice must reject every non-default
J813 VM reservation before any backend callback; later variable reservations
must carry their exact range through all command readers.

The source TTBAT interval itself must fit below OAS before entering the generic
walker. Checking only callback addresses misses an overflowing base+slot
calculation that wraps into low memory. Exercise UINT64_MAX-15 with VM slot1
and assert no table or payload callback.

Capability helper extraction must preserve every legacy descriptor field,
including both aperture segment IDs. Compare complete zero-initialized WDK
level descriptors for all three G14 levels, not only index widths.

The GPUVERSION query must not label a requested J813 geometry as a detected
T6020/G14S or claim an unmeasured BIOS. Exercise the actual query boundary with
the legacy strings, explicitly unverified J813 strings, and a short buffer.
