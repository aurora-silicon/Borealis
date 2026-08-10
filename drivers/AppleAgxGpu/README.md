# Apple AGX render-node driver

`AppleAgxGpu.sys` is a non-WDDM KMDF render-node driver for Apple AGX GPUs. It
exposes `\\.\AGXKMD` and the `kmd-uapi-core` IOCTL surface used by the
Honeykrisp Vulkan ICD. Display composition and WDDM live in separate drivers.

## Status

- The ARM64 KMDF image cross-builds against the pinned WDK/SDK.
- Portable UAPI validation, object tables, memory, UAT, firmware, queue, and
  command-stream seams are host-tested.
- The current T6020/G14X target identity and topology can be published through
  `GET_PARAMS`; architecture-only values are a fail-closed fallback.
- Hardware execution remains tracked in `NEEDS-HARDWARE.md` and build evidence
  in `BUILD-STATUS.md`.

## Security boundary

The INF grants full access to SYSTEM and Administrators and read/write access
to interactive users. The device is not world-accessible. This IOCTL surface
allocates GPU memory, programs page tables, and consumes user pointers; broaden
the ACL only after an explicit security review.

## Layout

- `src/driver/`: KMDF device, IOCTL, firmware, memory, power, and RTKit glue.
- `src/portable/`: host-testable dispatch and parameter publication.
- `cores/`: reusable protocol, memory, UAT, queue, command-stream, and shim
  seams. Each seam documents its own provenance.
- `tests/run-host-tests.sh`: acceptance gate for all portable components.
- `AppleAgxGpu.inx`, `.vcxproj`, `build-macos.sh`: Windows package and builds.

The user-mode stack is under `gpu/honeykrisp-port/`, `gpu/dxvk-port/`, and
`gpu/vkd3d-port/`; it is not part of this kernel driver.

## Build and test

```sh
drivers/AppleAgxGpu/tests/run-host-tests.sh
drivers/AppleAgxGpu/build-macos.sh
```

The build audits the ARM64 PE/imports and the required UAT invalidation
instructions. Code is MIT; source-specific provenance is recorded beside each
portable seam.
