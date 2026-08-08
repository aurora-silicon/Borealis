# AGX GPU bring-up — handoff

**Machine:** MacBook Pro 14-inch M2 Pro (J414s, Apple T6020/G14S B1),
Windows on ARM64 under the m1n1 hypervisor.
**Render driver:** `AppleAgxGpu.sys`, KMDF non-WDDM render node,
`ACPI\NTAS0023\0`.
**Last updated:** 2026-08-08. **Live build: 0.13.0.83.**

## Current state

| Capability | State |
| --- | --- |
| Vulkan API | **Working on hardware.** Honeykrisp advertises Vulkan 1.4.354. |
| Compute/buffer/image paths | **Passing.** Empty, fill, constants, shader verification, meta-clear/IMG2BUF, offscreen render and CPU readback pass. |
| Window-system presentation | **Passing.** 20 fresh one-frame processes, 120 frames, and 1,200 frames completed on the physical console. |
| Repeated process teardown | **Passing.** Firmware contexts, heap garbage, sync objects, VMs, BOs, queues, and bindings return to zero. |
| D3D11 through DXVK | **Working on hardware.** Feature level 11.0; compute 64/64 and raster/readback 8/8 pass. |
| dxgkrnl/WDDM miniport | Source bring-up transaction and memory/UAT backend build and test clean; controlled hardware start is next. |
| Accelerated DWM desktop | Not yet. Requires the WDDM submission/fence/present path and native D3D11 UMD DDI. |

The Vulkan result is a real runtime milestone, not a Khronos conformance claim:
the current machine does not have a dEQP/CTS binary staged. Do not describe the
ICD as conformant until the applicable Vulkan CTS profile passes.

## Reproducible evidence

The deployed signed package is
`build/apple-agx-gpu-stage/package`:

- INF SHA-256: `4a9f7abf5efa0b71c9ab51b4d659bbf7c96a5f0ca5d8e771af666e19d99e2d47`
- SYS SHA-256: `3883eb6daeb3a509daabd1b9074959da5eef9b5315f8f44b9413cda710966a97`
- CAT SHA-256: `0e788e4d2eda5b39b28db4d571ab285e21d1dcd7f0c7e1f4a2997eccbd0a9281`

Windows selected `oem71.inf`, reports version `0.13.0.83`, and the service is
running. The successful internal-storage boot log is:

`~/Library/Application Support/AuroraDbg/logs/boot-internal-storage-20260808-071631.log`

The secure-console validation output is on the guest at
`C:\NTASI\results\vulkan-83`. It contains 50 results with
`passed=true`, `required_failures=0`. The final health query recorded:

```text
submit_ioctl = materialize = prepare = 2690
prepare_failures = 0
sync_wait_pends = sync_wait_completions = 1348
wait_eval_error = 0
VM/BO/queue/binding objects = 0
BO backing objects = 0
terminal events = 0
all pipe-channel rptr == wptr
render submissions = 1343
compute submissions = 1347
```

The app-local D3D11 bundle is `build/j414s-d3d11-dxvk/arm64`. Its
production Honeykrisp ICD SHA-256 is
`e7912cc70edf787ac11262f27ac849732c2e55be3a74c6662c50597d47e55924`.
The strict hardware ladder passed at `C:\NTASI\evidence\d3d11-83d`:

```text
J414S_D3D11_SMOKE_PASS
adapter: Apple M2 Pro
feature level: 11.0
IDXGIVkInteropDevice: PRESENT
compute: VERIFIED 64/64
raster/readback: VERIFIED 8/8 exact
```

The elevated Vulkan loader ignores `VK_DRIVER_FILES`. For that test only, the
standard HKLM Vulkan ICD registration was switched to the bundle manifest, the
ladder was run, and the registry was restored. The live post-test state again
contains only `C:\NTASI\vulkan\icd\asahi_icd.json` enabled with DWORD `0`.

## Defects fixed on the path to 0.13.0.83

1. Fixed the GPU/FW-shared UAT protection class, which enabled the render
   pipeline.
2. Fixed image meta-pipeline descriptor typing and inserted the missing
   preshader async texture-state wait.
3. Made failed submissions propagate through sync objects and Vulkan waits
   instead of appearing successful.
4. Corrected binary semaphore RESET lifetime and deferred sync-object teardown.
5. Serialized the mailbox/Event consumer, fixed sentinel capacity, coalesced
   work-item ownership, and treated ISR budget exhaustion as backpressure rather
   than overflow.
6. Kept persistent work queues `new` only for creation/recovery. Re-registering
   them after every idle completion exhausted firmware queue registrations.
7. Added the fw13.5 compact `DestroyContext` transaction and waited for its
   DeviceControl acknowledgement before freeing firmware-visible backing.
8. Added exact heap-quarantine generation collection plus a bounded fake-context
   cache flush for long-lived queues.
9. Reclaimed completed timeline-point identities. Without this, the 256-entry
   async table deterministically failed around WSI frame 126.
10. Deferred file-close cleanup until all published work retired, so process
    exit cannot unmap GPU VAs underneath live firmware work.

Each fix has a focused portable/model regression, and the complete
`AppleAgxGpu` host gate passes.

## Next work

1. Deploy `AppleAgxWddm` in explicit FULL mode with a rollback package ready.
   Prove translated resources, carveouts, PMGR/ASC, context-0 UAT, RTKit,
   initdata, DeviceControl `rptr 0 -> 1`, mailbox delivery, and clean stop.
2. Move Honeykrisp allocation/map/bind ownership to dxgkrnl/D3DKMT while keeping
   the same firmware/UAT invariants.
3. Implement WDDM Event/fence/submission and paging DDIs, then validate the
   D3DKMT Honeykrisp bundle.
4. Bring up the native D3D11 UMD DDI and WDDM present path, then opt the adapter
   into desktop composition only after sleep/resume and rollback gates pass.
5. Stage the Vulkan CTS and run the 1.4 profile before making a conformance
   claim.

## Operating rules

- Boot only with `abg boot start --profile internal-storage`; do not use
  `abg windows`.
- Shut Windows down cleanly with `shutdown /s /t 0 /f` before a boot-chain
  change.
- Use bounded direct SSH to `j414s`; do not depend on a serial agent.
- Preserve the first AGCF/AGAF telemetry blob after a failure. A terminal GPU
  event poisons the adapter for that boot; subsequent `VM_CREATE` failures are
  consequences, not independent evidence.
- The hypervisor monitor recognizes the observed 0x101, 0x3B, and nested
  crash-dump 0x1DB signatures after bounded SSH loss and persists evidence.
- `AgxForceStart` and the persistent start/crash guard were removed in 0.13.0.70.
- Keep live/untrusted GPU memory reads disabled in release diagnostics. Driver-
  owned queue, pipe, and BufferManager snapshots are safe.
- Bump `DriverVer` for every package or Windows may retain an older image.

## Reference and build

- Asahi driver authority:
  `/Users/dj/Developer/reference-brcmfmac-asahi/drivers/gpu/drm/asahi/`
- Honeykrisp worktree:
  `/Users/dj/Developer/Asahi/worktrees/mesa-agx-failclosed-g15-g17/`
- m1n1 AGX reference:
  `/Users/dj/Developer/AuroraSilicon/m1n1/proxyclient/`

AGX firmware structures are packed with one-byte alignment. Trust the pinned
Asahi layout and version gates, not approximate `unk_NN` field names.

```sh
export AURORA_ASAHI_WORKSPACE=/Users/dj/Developer/Asahi/windows-on-apple-silicon
zsh tools/internal/driver/build-apple-agx-gpu-package.sh
zsh drivers/AppleAgxGpu/tools/build-submit-query-macos.sh
```
