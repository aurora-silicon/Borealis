# Apple ANS/NVMe Storage Controller Driver

ARM64 storage-driver work for the Apple ANS ("Apple NVMe Storage") internal
boot storage controller. ANS is a coprocessor (ASC mailbox + RTKit firmware)
fronting the real NVMe controller: the AP never speaks raw PCIe NVMe to it.
T8015-class ANS uses conventional submission-queue tails with 128-byte I/O
entries. T8103 and the ANS2/ANS3 compatibles supported by current Asahi Linux
use a linear submission queue (slot index = command tag = doorbell value) and
a proprietary NVMMU with a per-tag 128-byte TCB. Both use Apple-modified
64-byte SQEs / 16-byte CQEs.

| Hardware class | Asahi compatibles | Submission | Queue depths |
| --- | --- | --- | --- |
| T8015 | `apple,t8015-nvme-ans2` | conventional SQ, 128-byte I/O stride | admin 16, I/O 16 |
| T8103 and later | `apple,t8103-nvme-ans2`, `apple,nvme-ans2` fallback | linear SQ + NVMMU | admin 2, I/O 64 |

## Provenance

`AppleNvmeCore.c` / `AppleNvmeCore.h` began as a port of the MIT-licensed
m1n1 driver (`repos/m1n1/src/nvme.c`) via the WindowsASi seam
`apple-nvme-core`. The proprietary TCB layout, DMA direction flags, and
`NVMMU_TCB_STAT` offset are cross-checked against Asahi Linux's maintained
`drivers/nvme/host/apple.c`; that caught an older m1n1 offset typo and a
less-specific bidirectional DMA setup. The implementation in this repository
is MIT-licensed.

## Architecture and validation

**Portable, host-tested (`AppleNvmeCore.c/.h`):**

- `struct ntasi_ans_sqe` (64 B), `struct ntasi_ans_cqe` (16 B),
  `struct ntasi_ans_tcb` (128 B) — packed wire layouts with
  `_Static_assert` on every field offset and total size, re-checked at
  runtime via `offsetof`/`sizeof` in the tests.
- The `NTASI_ANS_REG_*` register offset table, checked against a golden
  table and Asahi Linux's `apple.c`, including `NVMMU_TCB_STAT` at `0x28120`.
- Separate T8015 and T8103 hardware contracts, including legacy 16-entry
  standard SQ-tail doorbells and the 128-byte T8015 I/O stride.
- `ntasi_ans_aqa()`, `ntasi_ans_max_pend_cmds()`, `ntasi_ans_nvmmu_num()` —
  including the easily-confused actual-depth encoding of `MAX_PEND_CMDS`.
- Linear and conventional SQ doorbells plus standard CQ doorbells.
- Direction-aware `ntasi_ans_tcb_fill()` and the command builders
  (`ntasi_ans_cmd_flush`, `ntasi_ans_cmd_rw`, `ntasi_ans_cmd_create_iocq`,
  `ntasi_ans_cmd_create_iosq`, `ntasi_ans_cmd_delete_q`).
- The CQ head/phase consumer state machine (`ntasi_ans_cqe_ready`,
  `ntasi_ans_cqe_code`, `ntasi_ans_cq_advance`).

**Firmware block layer (`AppleNvmeBlockCore.c/.h`):**

- Builds the standard NVMe Identify Namespace command and parses NSZE,
  FLBAS, and the selected LBAF from the 4096-byte response.
- Rejects zero-sized, sub-512-byte, and metadata-bearing namespace formats
  that cannot be represented by EFI Block I/O.
- Exposes polling-friendly read, write, and flush paths with a reusable 4 KiB
  DMA bounce buffer, so arbitrary EFI caller-buffer alignment is safe.
- Uses spec-correct zero-based NLB (`cdw12 = 0`) for each one-block command;
  the fake ANS disk backend verifies Identify, range checking, both DMA
  directions, exact read/write disk bytes, unaligned callers, flush, and error
  propagation.

**Scatter/gather data mapping (`AppleNvmePrpCore.c/.h`):**

- Converts ordered DMA segments into direct PRP1/PRP2 mappings or chained
  4 KiB PRP-list pages, including an unaligned first PRP.
- Accepts scatter/gather discontinuities only at controller-page boundaries,
  rejects short/overflowing/misaligned layouts, zeroes list pages before use,
  and reserves the final nonterminal entry as the next-list pointer.
- Host tests cover direct mappings, discontiguous page-aligned segments,
  514-page transfers spanning two lists, capacity failures, and malformed
  layouts under both normal and ASan/UBSan builds.

**Portable controller lifecycle (`AppleNvmeControllerCore.c/.h`):**

- Callback-based MMIO, DMA-barrier, and ASC/RTKit-service interfaces shared by
  firmware, Windows, and an emulated backend.
- The complete post-RTKit startup for both hardware classes: ANS boot-status
  gate, conditional linear-SQ/NVMMU programming, controller disable,
  admin-queue setup, explicit standard CC queue-entry sizes, controller
  enable, then I/O completion/submission queue creation.
- Serialized tag-0 submission with SQE/TCB publication barriers, CQ phase/tag
  validation, NVMMU TCB invalidation, completion acknowledgement, result/status
  propagation, and bounded polling.
- Clean firmware handoff: delete I/O SQ/CQ, request normal shutdown, wait for
  `CSTS.SHST_DONE`, disable, and wait for `CSTS.RDY` to clear.
- A fake-MMIO backend verifies both hardware classes, exact register values and
  command ordering, T8015's 128-byte stride and tail wrap contract, linear
  TCB handling, read completion, failure classes, and clean stop under both
  the host compiler and Clang ASan/UBSan.
- A stateful end-to-end backend joins the shared ASC, RTKit, SART, controller,
  and block cores. It performs boot, all four system-buffer mappings, queue
  creation, Identify, two-block write/read, flush, clean shutdown, RTKit sleep,
  SART teardown, complete restart, and persistent readback for T8015/SARTv0,
  modern SARTv2, and modern SARTv3 profiles. The same test also compiles and
  passes directly against Mu's byte-identical copies of these shared cores.

No physical MMIO mapping, timing source, or ADT parsing lives in these cores.
The sibling `AppleRtkit` runtime supplies the ASC/RTKit lifecycle; Mu and
Windows platform layers connect both cores to discovered resources and SART.

**Windows boot miniport (`AppleNvme.c`):**

- A physical, boot-start StorPort miniport. It has no PCIe or GIC dependency;
  the driver talks directly to ASC/RTKit, SART, and ANS MMIO and currently
  polls the native ANS completion queues.
- Packaging is boot-source-specific. The normal external-boot and read-only
  validation packages keep `AppleNvmeSart3` demand-start, so a failed internal
  controller cannot take down USB boot. Set
  `NTASI_APPLE_NVME_INTERNAL_BOOT=1` only for an offline package injected into
  a Windows installation whose system volume is on J414s ANS; that mode seals
  `AppleNvmeSart3` as `BOOT_START` and records the choice in `BUILD-MODE.txt`.
- The matching Mu firmware discovers `/arm-io/ans` and `/arm-io/sart-ans`
  from the live Apple Device Tree and publishes `\\_SB.ANS0` with three
  ordered ACPI memory resources (ASC CPU/mailbox, ANS NVMe, and SART) plus a
  real interrupt resource. Windows sees platform GSIV 38; the AIC2 CSRT maps
  it to T6020's physical line 1832. Exact 26200.8037 StorPort disassembly and
  an immutable Windows A/B prove this is required even while I/O completions
  remain polled: a non-NULL MMIO-only resource list returns
  `STATUS_NOT_FOUND` before `HwInitialize`, whereas the SPI-resource control
  boots and exercises the complete ANS data path.
- The dedicated line is level-high, so the ISR cannot merely claim it. It uses
  status-first DMA acquire ordering, consumes a phase-valid completion,
  invalidates the TCB, advances the CQ, and writes the CQ-head doorbell before
  EOI. The CQE is held in a per-queue deferred slot and delivered exactly once
  to the serialized poller through `StorPortSynchronizeAccess`. Empty heads
  are claimed only as delayed deliveries after an earlier acknowledgement.
- Every hardware model installs interrupt `DevicePolicy=3`, matching the
  native-AIC all-processor connection invariant and preventing a physical
  source from reaching a CPU with no StorPort vector object.
- ACPI IDs select exact hardware profiles: `NTAS1000` for T8015/SARTv0,
  `NTAS2002` for modern ANS/SARTv2, and `NTAS2003` for modern ANS/SARTv3.
- Uses one 16 MiB StorPort uncached common-DMA extension for aligned queues,
  TCBs, PRP-list pages, a fallback bounce page, and RTKit shared memory.
  RTKit-owned buffers are admitted through SART without disturbing entries
  inherited from firmware; only entries allocated by this driver are removed.
- Boots all required RTKit endpoints, starts the controller, identifies
  namespace 1, and exposes a single SCSI disk. The standard package remains
  writable for the QEMU persistence proof. A separately compiled validation
  package requires the exact `readonly=1` DriverParameter before
  `HwFindAdapter` proceeds, reports SCSI write protection, rejects every WRITE
  CDB before PRP construction, and completes cache-flush requests without an
  ANS media command. READ/WRITE
  6/10/12/16, FUA, SYNCHRONIZE CACHE, capacity, inquiry/VPD, mode pages,
  report-LUNs, verify, reset, stop, restart, and shutdown paths are present.
- Normal I/O uses the StorPort scatter/gather list directly through PRP1,
  PRP2, and chained PRP pages. A proven one-logical-block bounce path handles
  a scatter/gather shape that ANS cannot represent directly.
- The PMGR ACTIVE transition is pinned to Asahi Linux
  `e8efe09d4f378992c890d181d65e2ed8d8cb1194`: it clears `DEV_DISABLE`,
  `PS_RESET`, automatic-management, and stale flag bits before requesting
  state `0xf`. This is required even when `PS_ACTUAL` already reads active;
  retained disable/reset controls otherwise poison the following `ps_ans2`
  reset transaction.
- Persistent telemetry v4 reports the exact startup stage/substage, all four
  PMGR values, the active PMGR domain, its last read/write and operation
  counts, SART ownership, controller registers, command data, and interrupt
  observations. Both the host and WinPE decoders remain compatible with v2
  and v3 records.
- StorPort D-state requests quiesce ANS/RTKit on D1-D3 and perform a complete
  SART/RTKit/ANS restart on D0. Initialization failures identify the exact
  SART, ASC, RTKit, controller, or namespace stage in the kernel debug log.

Build the validation-only binary and stage without replacing the standard
QEMU artifact:

```sh
the Apple NVMe package builder
the Apple NVMe stage builder
the Apple NVMe catalog builder
tools/driver verify nvme -- build/apple-nvme-readonly-stage
```

The validation build embeds `NTASI_APPLE_NVME_READONLY_REQUIRED=1`; an INF/SYS
mix that omits `readonly=1` fails adapter discovery rather than falling back to
writable operation.

**Mu firmware driver (`AppleNANDStorageDxe`):**

- Discovers the same legacy/linear ANS and SARTv0/v2/v3 variants directly
  from ADT, starts ASC/RTKit and ANS, identifies namespace 1, and installs EFI
  Block I/O for the internal SSD. The generic/QEMU source supports writes; the
  isolated first-hardware candidate at Mu `f362488` enforces read-only media
  and removes write/flush submissions.
- Uses SART-backed allocations for RTKit shared buffers and aligned DMA for
  ANS queues/TCBs. Read, write, flush, media/range checking, and arbitrary EFI
  caller alignment are handled by the shared block core.
- Handoff is profile-specific. Existing diagnostic profiles quiesce NVMe and
  RTKit, stop the coprocessor, close the complete SART allow list, and leave
  their DMA pages reserved. The `internal-storage` profile instead preserves
  the live RTKit/ASC instance, reserved buffers, and SART grants while
  quiescing only Mu's NVMe queues/controller. This driver's explicit
  warm-adoption path wakes the running coprocessor and constructs fresh queues;
  it never inherits Mu command IDs or ring state.

## Open questions (carried over from the seam, still unresolved)

These are inherited from the `apple-nvme-core` seam's own README and are
**not** resolved here — this driver encodes only what `nvme.c` actually
does, not a guess at ANS2 behavior `nvme.c` itself never exercises:

1. **TCB `length` semantics.** Asahi Linux establishes that this wire field
   is 16 bits and receives the low 16 bits of RW `cdw12`. Whether ANS treats
   it purely as NVMe NLB or as an additional DMA bound still needs hardware
   tracing.
2. **NLB semantics.** The block core now follows standard NVMe zero-based NLB,
   consistent with Linux. Physical-hardware write testing remains required.
3. **Multiple commands in flight.** m1n1 always uses tag 0 — never proven
   concurrently. Concurrent tags, per-tag doorbell-write ordering, and
   completion ordering are inference from the NVMMU design, not observed
   behavior.
4. **Interrupt mode and concurrency.** The Windows path remains deliberately
   half-duplex and polling, matching the serialized controller core, but the
   physical StorPort adapter still requires an interrupt descriptor to start.
   Mu publishes GSIV 38 and the HAL translates it to physical AIC line 1832.
   The ISR now consumes/acknowledges a ready CQE and hands it exactly once to
   the synchronized poller; host race tests cover the ISR-before-first-probe
   case. Fully interrupt-driven completions and concurrent tags remain a later
   performance milestone.
5. **WRITE command field layout.** `ntasi_ans_cmd_rw()` accepts an
   `opcode` parameter so it can build both READ and WRITE commands, but
   m1n1's `nvme.c` has no `nvme_write()` — only flush and read are
   implemented there. Extending the same field layout to WRITE is a
   documented generalization by symmetry with spec-standard NVMe RW
   command fields, not something independently verified in `nvme.c`.

## Host tests

```sh
drivers/AppleNvme/tests/run-host-tests.sh
tools/driver build nvme
```

Uses `-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror` (matching
`AppleSpiHid`'s runner), and repeats under Clang ASan/UBSan when `clang` is
available. The verbatim-preserved `AppleNvmeCore.c/.h` compiles clean under
this full flag set, including `-Wconversion` — no core edits were needed.

## Status

The build script compiles every Windows integration and shared-core source for
ARM64 with WDK 26100 at `/W4 /WX`, links a native AA64 StorPort binary, checks
its machine/import table, and emits reproducible SHA-256 sums. The five host
suites run under both the normal compiler and Clang ASan/UBSan. The Mu driver
and generated ANS ACPI device build in the supported platform firmware.

This is implementation and emulation evidence, not a claim of physical-disk
qualification. Read/write, sleep/resume, reset, crashdump/hibernate, and power-
loss testing must still be completed on each hardware family before calling
the system-disk path production-safe. Until that matrix passes, use a backed-up
test installation and assume that writes to an internal SSD can destroy data.
