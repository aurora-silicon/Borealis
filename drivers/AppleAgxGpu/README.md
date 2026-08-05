# Apple AGX GPU kernel-mode driver (AppleAgxGpu)

`AppleAgxGpu.sys` is a **thin, non-WDDM KMDF "render node" driver** for the
Apple AGX GPU (target: **J414s / T6020 / M2 Pro, AGX G14X**). It exposes
`\\.\AGXKMD` (device interface `GUID_DEVINTERFACE_AGXKMD`), dispatching
`IRP_MJ_DEVICE_CONTROL` to one handler per `kmd-uapi-core` ioctl id — a
Windows analogue of the Asahi Linux DRM render-node uapi, not a WDDM display
adapter. There is no `DxgkInitialize` anywhere in this tree; a Vulkan ICD
does not require a WDDM adapter, and WDDM is a materially larger, later
commitment this driver deliberately does not take on.

The complete driver source is cross-built on macOS with clang-cl/lld-link
against staged WDK/SDK 26100 into a real ARM64 KMDF image. The build audits
the PE and imports and disassembles the UAT object to require the actual
`TLBI ASIDE1OS` + `DSB SY` instructions. It has never been installed or run
on the J414s; `BUILD-STATUS.md` records the current hash and proof boundary.

## Who may open `\\.\AGXKMD` (the render-node ACL)

The device's security descriptor is supplied by the **INF**, in
`[AppleAgxGpu_Device.NT.HW]`'s `Security` value — not by
`WdfDeviceInitAssignSDDLString`. `AppleAgxGpu.inx` carries the full rationale
for that split and for each principal; the short version is that wdmsec.h
reserves the code-assigned descriptor for raw PDOs, an INF-applied descriptor
can be read back from the running machine's devnode key with `reg query`, and
a rejected SDDL inside `WdfDeviceCreate` would convert an access-control
problem into a device that will not start.

```
D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)
```

SYSTEM and `BUILTIN\Administrators` get full access; `NT AUTHORITY\INTERACTIVE`
gets `GENERIC_READ | GENERIC_WRITE`, which is exactly the desired access the
honeykrisp ICD passes to `CreateFile` on this path, and every ioctl is
`FILE_ANY_ACCESS`. Deliberately **not** `Everyone`/`Authenticated Users`: the
Linux render node this driver mirrors is in practice handed to the user on the
active seat by logind rather than to the world, `INTERACTIVE` (S-1-5-4) is the
Windows spelling of that same idea, and this ioctl surface — which takes user
pointers, allocates device memory and programs GPU page tables — has never been
fuzzed or security-reviewed.

Before 0.8.24.0 no descriptor was assigned anywhere in the package.
**MEASURED on the live J414s, 2026-08-05:** from an SSH session whose token
carries `BUILTIN\Administrators` as *Enabled* and `High Mandatory Level`, both
`\\.\AGXKMD` and the device-interface path
`\\?\ACPI#NTAS0023#0#{5c1b1e9e-…}` returned `ERROR_ACCESS_DENIED`, while the
same probe binary run as SYSTEM opened immediately;
`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0023\0` had no `Security` value
and the Display class key has none either, so the devnode was running on a
system default. `AgxkmdEvtFileCreate` has no `STATUS_ACCESS_DENIED` path, so
that refusal never reached the driver.

## What GET_PARAMS publishes

`GET_PARAMS` publishes the **measured** T6020 identity whenever one exists —
generation, variant, revision, cluster/core topology, core masks and maximum
frequency — and falls back to the architecture-only provisional record only
when nothing has been measured. Firmware state is not part of that decision:
those values come from the powered SGX identity block and the ACPI `_DSD`, not
from the firmware coprocessor, which is also how Linux Asahi answers the same
ioctl (`drivers/gpu/drm/asahi/file.rs:304-330`). The selection and its
consistency checks are the host-tested
`agxkmd_t6020_params_publish()` in `src/portable/`; the invariant that a live
firmware instance never sees a provisional identity is preserved in
`ioctl_params.c`.

This matters because Mesa refuses a device with no topology.
`agx_chip_from_params()` picks the command-stream architecture from
`gpu_generation` plus `num_clusters_total` alone and returns
`AGX_CHIP_UNKNOWN` for zero clusters, and `agx_open_device()` then rejects the
device outright — so a KMD that has measured everything and reports zero
clusters enumerates as no Vulkan physical device at all.

## What is and isn't ported here

This directory began as a relocation of the earlier
`~/Developer/WindowsASi/gpu/agxkmd/` baseline into this repo's
`drivers/Apple<Name>/` layout (`ACPI\NTAS0023`). The isolated J414s branch now
extends it materially: real MDL BO backing, per-file ownership, a portable GPU
VA binding registry, mutable UAT page tables, journaled VM_BIND transactions,
transactional close-time unbind with dependency-safe failure retention, TTBAT
handoff publication, audited ARM64 TLB invalidation, and a Windows binding for
the shared ASC/RTKit runtime. Its reusable backing allocator supports the
cached private and noncached shared policies used by current Asahi, retries
boundedly until every 16-KiB physical group is aligned and contiguous, and
maps only typed protection classes in their canonical context-0 ranges. An
exact mapping registry prevents TTBR teardown while any alias remains live.
A portable T6020 resource contract
now validates the shipped Asahi ASC/SGX topology and dynamic ADT carveouts
before the KMD maps any aperture. Exact m1n1 calibration capture, Project Mu
reservation/ACPI generation, AIC alias publication, a signed catalog, and a
GPU-only probe-first RAM-WinPE package are now host-verified under
`integration/hardware/m2-pro/gpu/`. Their physical execution/proof, firmware
acceptance, submission, completion, and recovery remain fail-closed. The exact
G14X/firmware-13.5 root
and runtime
pointer graph is now host-built from strict DVA inputs, with the large
HwDataA/HwDataB/Globals blocks intentionally consumed as opaque
m1n1/Asahi-generated data. The KMD now maps those bootloader reservations
read-only, rejects zero placeholders, copies them into the owned/mapped graph,
builds the root/runtime records, publishes the exact compact channel graph,
queues DeviceControl Initialize, and sends bounded INIT/DevCtrl/KickFW
messages in current-Asahi order.
Firmware
lifecycle code is ordered ASC start → context-0 UAT → RTKit boot, with reverse
ownership teardown before any page-table backing can be released. Powered SGX
identity registers and the ADT performance tables now feed a strict measured
T6020 `GET_PARAMS` gate; the corresponding ACPI data path and hardware proof
are not yet available.

## Directory layout

```
drivers/AppleAgxGpu/
  README.md               This file.
  BUILD-STATUS.md          The real WDK-host build run (mechanical fixes,
                            the one external blocker, verification performed).
  NEEDS-HARDWARE.md         The hardware ledger: every TODO_GPU site, why it
                            needs the real J414s/G14X firmware peer, and
                            what evidence would resolve it.
  AppleAgxGpu.vcxproj       KMDF ARM64 project (renamed from agxkmd.vcxproj).
  AppleAgxGpu.inx            INF (renamed from agxkmd.inx; ACPI\NTAS0023).
  Build-Arm64.ps1            WDK-host build helper, modeled on AppleSpi3Diag's.
  Makefile                   `make test` -> src/portable, same as the source tree.
  src/
    driver/                  KMDF implementation; cross-compiles with the
                              staged WDK (not a host-native target). driver.c,
                              device.c, ioctl*.c,
                              submit.c, firmware.c, rtkit.c, power.c, uat.c, objtable.c,
                              completion.c, agxkmd.h, agxkmd_todo.h.
    portable/                Host-compilable. No WDK. Ioctl argument
                              validation, object-table bookkeeping, ctl-code
                              dispatch decode. agxkmd_{dispatch,objtable,
                              validate}.[ch], test_agxkmd_portable.c, Makefile.
  cores/                     The GPU driver-core seams this KMD (and its
                              siblings) are a thin shell around. Each is a
                              self-contained, host-tested module with its own
                              MIT SPDX header, README, and Makefile -- see
                              "The seams" below.
  tests/
    run-host-tests.sh        THE ACCEPTANCE GATE. Runs src/portable's test
                              plus every cores/* seam's own test, standalone.
```

## The seams (`cores/`)

Most baseline seams were copied from `~/Developer/WindowsASi/src/<seam>/`
into `cores/<seam>/`. They remain MIT-licensed and host-testable. RTKit is the
intentional exception: the KMD consumes the shared `drivers/AppleRtkit`
implementation and adds only an AGX-specific UAT composition locally. This
branch has also extended `agx-uat-core` with mutable allocation, map/unmap,
rollback/reclaim, and current Asahi handoff layouts.

| Seam | What it contributes to AppleAgxGpu | In `agxkmd.h`'s include list? |
|---|---|---|
| `kmd-uapi-core` | The ioctl ABI: every argument struct, the 23 ioctl ids, `ntasi_kmd_uapi_cmd_to_ctl()` (drm-cmd -> Windows `CTL_CODE`). | Yes |
| `kmd-syncobj-core` | Fence/timeline semantics: the pure state machine `ioctl_sync.c` wraps almost verbatim. | Yes |
| `agx-uat-core` | GPU MMU (UAT) PTE/TTBR encode-decode + VA->index math: `uat.c`. | Yes |
| `agx-cmdstream-core` | RTKit GPU messages, channel ring math, stamps, work-command/microsequence packing: `submit.c`, `completion.c`. | Yes |
| `agx-resource-core` | Fail-closed T6020 `_CRS` memory ordering, fixed Asahi ASC/SGX apertures, mailbox subrange/IRQ identity, and dynamic UAT carveout validation. | Yes |
| `agx-initdata-core` | The firmware initdata graph shape: `firmware.c`. | Yes |
| `agx-rtkit-transport-core` | GPU ownership and 16-KiB UAT mapping of RTKit system buffers over the shared runtime. | Yes |
| `../AppleRtkit` | Shared bounded ASC mailbox, management codec, lifecycle, endpoint startup, quiesce/sleep, and crash/system-buffer protocol. | Yes |
| `apple-pmgr-core` | PMGR power-state register math: `power.c`. | Yes |
| `agx-genxml-pack-core` | AGX genxml descriptor/command bit-packing (`agx_pack`). Not currently `#include`d by `agxkmd.h` — its present consumer is the sibling `gpu/d3d12-agx` driver in the source project — vendored here per this port's task brief as part of the GPU driver-core seam family. | No |
| `kmd-extmem-core` | Win32 external memory / external semaphore (shared-handle) contract. Not currently `#include`d by `agxkmd.h` — a forward-looking seam for `KHR_external_memory_win32`/`_semaphore_win32` once the honeykrisp Vulkan UMD needs it. | No |
| `kmd-uapi-conformance-core` | ABI conformance check between `kmd_uapi.h` and the real upstream `asahi_drm.h`/`drm.h`. Runs conditionally when the pinned Mesa worktree is present. | No |
| `ntagx-shim` | A user-mode, in-process, GPU-free fake KMD implementing the same `kmd-uapi-core` ioctl surface — lets a UMD (the honeykrisp Vulkan ICD) be exercised without a real GPU or a real KMD. Not linked into `AppleAgxGpu.sys` itself; a standalone host-tested harness. | No |

## Host tests (the acceptance gate)

```sh
sh tests/run-host-tests.sh
```

runs `src/portable`'s own test (equivalent to the source tree's
`make -C src/portable test`) plus every `cores/*` seam's test, each via its
own `Makefile` (`-std=c11 -O2 -Wall -Wextra -Werror -Wpedantic`).
`kmd-uapi-conformance-core` runs automatically when the pinned
`mesa-agx-failclosed-g15-g17` worktree is present and otherwise prints an
explicit skip. To select another checkout:

```sh
make -C cores/kmd-uapi-conformance-core MESA_WORKTREE=/path/to/worktree test
```

## The KMDF build (verified cross-build and WDK-host history)

The current isolated branch builds a real ARM64 KMDF image locally with:

```text
./drivers/AppleAgxGpu/build-macos.sh
```

It uses clang-cl/lld-link against the staged WDK/SDK 26100, checks the PE
machine and KMDF import, and disassembles the UAT object to require the real
`TLBI ASIDE1OS` + `DSB SY` sequence. `BUILD-STATUS.md` records the current
hash and acceptance results.

The native Windows path remains:

```text
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

from a Visual Studio Developer Command Prompt with the Windows 11 WDK
installed (ARM64 only — there is no x64 configuration, matching
`AppleAgxGpu.vcxproj`). `BUILD-STATUS.md` retains the earlier MSVC history
and mechanical fixes. The current tree no longer has the old packed-header
cross-build blocker. Nothing has yet been installed, loaded, or run on the
J414s — compilation is not hardware proof.

## What is host-tested vs. hardware-gated

Every ioctl handler, seam, and object-table operation that is **pure logic —
no MMIO, no live firmware, no WDK type** lives in `src/portable/` or
`cores/*` and is exercised by `tests/run-host-tests.sh`. Everything in
`src/driver/` either calls into that tested logic, is WDF-shaped scaffolding
(dispatch tables, object lifetime, locking) around it, or is a `TODO_GPU`
stub (`src/driver/agxkmd_todo.h`'s three macros — `grep -rn 'TODO_GPU_'
src/driver/` is the literal "what remains" checklist). `NEEDS-HARDWARE.md`
is the authoritative ledger of every one of those sites: ACPI/ADT resource
discovery, the RTKit firmware boot handshake, the G14X initdata graph,
live UAT resource publication, ring/doorbell MMIO, async wait completion,
completion-interrupt registration, TDR/recovery, power sequencing,
`GET_PARAMS`/`GET_TIME` live values, BO backing-memory pool selection, and
`GEM_BIND_OBJECT` firmware registration — each with what's missing, why it
needs the real J414s/G14X firmware peer, and what evidence would resolve
it. Nothing here guesses a hardware constant or an AGX bit layout; every
`TODO_GPU` site fails closed (`STATUS_NOT_IMPLEMENTED` for ioctls,
non-fatal-but-flagged for internal routines like firmware boot).

The generic ASC/RTKit lifecycle implementation from the J414s display/WDDM
work is linked directly from `drivers/AppleRtkit`. AppleAgxGpu composes it
through `agx-rtkit-transport-core`; DCP's DART-backed transport and mailbox
state remain display-owned, while AGX owns a separate GFX/GFX1 mailbox
instance and canonical UAT-backed system buffers.

The device is demand-start and never boot-critical (`AppleAgxGpu.inx`'s
`StartType = 3`): a load or firmware-boot failure degrades to WARP/Basic
Display, never blocks Windows from booting.

## The user-mode stack on top (not in this directory)

`AppleAgxGpu.sys` is the kernel half of a two-part port. The user-mode half
— the honeykrisp Vulkan ICD (`vulkan_asahi.dll`) and DXVK/
vkd3d-proton translation layers — talks to this driver's `\\.\AGXKMD` device
via `DeviceIoControl`, mirroring the same `kmd-uapi-core` ioctl surface this
driver implements. That stack is **not a KMDF driver** and is handled
separately under `gpu/honeykrisp-port/`, `gpu/dxvk-port/`,
`gpu/vulkan-loader-port/`, and `gpu/vkd3d-port/`. Current ARM64 artifacts are
assembled by `gpu/vkd3d-port/package-runtime.sh`; `cores/ntagx-shim/` is the
host-testable stand-in that lets that UMD be exercised without either a real
GPU or this real KMD.

## Inherited relocation history

The list below records the initial scaffold relocation. It is historical, not
an assertion that the active J414s implementation remains byte-identical to
`~/Developer/WindowsASi/gpu/agxkmd/`; the current changes are summarized above
and in `BUILD-STATUS.md`.

1. **Renamed** `agxkmd.vcxproj` -> `AppleAgxGpu.vcxproj`, `agxkmd.inx` ->
   `AppleAgxGpu.inx` (`_SCAFFOLD_SPEC.md` item 4). Inside them: `TargetName`,
   `RootNamespace`, `CatalogFile`, the `AddService`/`KmdfService` names, and
   every `%AppleAgxGpu.*%` string changed from `agxkmd`/`AGXKMD` to
   `AppleAgxGpu`; a fresh `ProjectGuid` was generated (not reused from
   `agxkmd.vcxproj`); the enumeration ID changed from the placeholder
   `root\AGXKMD` to the dedicated GPU project ID `ACPI\NTAS0023`
   (`_SCAFFOLD_SPEC.md`'s driver table). The `<Inf Include=...>` item group
   was written out explicitly (`Architecture`/`SpecifyArchitecture`/
   `CopyOutput`, matching `AppleSpi3Diag.vcxproj`'s convention) instead of
   the original's directory-wide `*.inx` glob — behaviorally equivalent
   since exactly one `.inx` file exists in this directory either way, but
   **this specific change is unverified on a real WDK host** (this port has
   no Windows/WDK machine available); every other build-relevant setting
   (KMDF 1.15 pin, `/std:c11` via `AdditionalOptions`, `WarningLevel`,
   every `ClCompile`/`ClInclude` source list) is untouched from the
   proven original. Internal C identifiers (`AgxkmdEvtDeviceAdd`,
   `AGXKMD_DEVICE_CONTEXT`, `GUID_DEVINTERFACE_AGXKMD`, the
   `\\.\AGXKMD` symbolic link, `AGXKMD_*` constants throughout
   `src/driver/`) were **not** renamed — only the four build-identity
   surfaces the task specifies (`TargetName`, catalog, service names, ACPI
   id) changed, to minimize risk to the verified build.
2. **`#include` paths fixed**, nothing else, in `src/driver/agxkmd.h` (7
   includes) and 5 files under `src/portable/`
   (`agxkmd_validate.c`, `agxkmd_objtable.h`, `agxkmd_dispatch.h`,
   `agxkmd_validate.h`, `test_agxkmd_portable.c`), plus
   `src/portable/Makefile`'s `-I`/source-list paths: the original
   `"../../../../src/<seam>/..."` (reaching a repo-root `src/` in the
   source project) became `"../../cores/<seam>/..."` (reaching this
   directory's own `cores/`). Every `cores/*` seam's own Makefile is
   untouched — none of them referenced the old path depth to begin with
   (each is self-contained, or, for `ntagx-shim`, uses a same-parent
   relative `-I../kmd-uapi-core` that still resolves unchanged under
   `cores/`).
3. **Added** `Build-Arm64.ps1` (modeled on `AppleSpi3Diag/Build-Arm64.ps1`,
   `AppleAgxGpu`-substituted throughout) and `.gitignore` (template's,
   plus this driver's own host-test build artifacts) — neither existed in
   the source tree.
4. **Added** `tests/run-host-tests.sh` (the acceptance gate) — the source
   tree only had `make test` at two levels (top-level `Makefile` ->
   `src/portable`); this script additionally runs every `cores/*` seam
   standalone and documents the one exclusion.
5. This `README.md` was rewritten for this repo's layout and conventions.
   `BUILD-STATUS.md` retains the original WDK-host narrative below its
   authoritative current update; `NEEDS-HARDWARE.md` is maintained as the
   current J414s proof ledger.

## Provenance and license

Every file under `src/` and `cores/` carries `SPDX-License-Identifier: MIT`
(this repo's convention for m1n1-derived logic ported to a from-scratch,
Windows-shaped implementation — never a copy of GPL Linux/Asahi source).
Each `cores/<seam>/README.md` documents that seam's own provenance in
detail (m1n1/Asahi register and protocol references, Mesa `agx_pack`/genxml
citations, upstream `asahi_drm.h` citations, etc.) — this file does not
duplicate those citations. `BUILD-STATUS.md` and `NEEDS-HARDWARE.md` are the
authoritative record of what's proven to compile and what's fail-closed
pending real hardware, respectively.
