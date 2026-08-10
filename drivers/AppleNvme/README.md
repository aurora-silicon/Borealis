# Apple ANS/NVMe storage driver

ARM64 StorPort driver for Apple's ANS internal-storage coprocessor. ANS uses an
ASC/RTKit firmware endpoint in front of an Apple-modified NVMe controller; it
is not a standard PCIe NVMe device.

> Internal-storage testing can destroy data. Use a backed-up installation until
> read/write, reset, sleep, hibernate, crash dump, and power-loss qualification
> has passed for the target hardware.

## Supported controller models

- T8015: conventional submission queues with 128-byte I/O entries.
- T8103 and later ANS2/ANS3: linear tag-indexed submission queues, Apple NVMMU
  TCBs, and 64-byte SQE/16-byte CQE formats.
- SART v0/v2/v3 runtime allocation without disturbing firmware-owned entries.

Generation, resources, queue model, SART layout, and interrupt routing are
platform data. Unknown hardware fails closed.

## Status

- Portable command, queue, PRP, block, SART, RTKit, adoption, and concurrency
  logic is host-tested with sanitizers.
- The ARM64 StorPort image builds at `/W4 /WX` and the Mu firmware driver uses
  the shared contracts.
- Warm handoff adopts the preserved coprocessor/SART state but constructs fresh
  controller queues.
- Crash-dump source/build contracts are implemented: dump mode consumes the
  StorPort-provided region and avoids normal PnP allocation, telemetry, mapping,
  passive initialization, and destructive reset paths.
- Physical crash-dump qualification remains pending: verify Event 46 is absent,
  force a controlled bugcheck, and open the resulting dump with matching
  symbols.

## Layout

- `AppleNvme.c`, `.h`, `.inx`: StorPort adapter and target integration.
- `AppleNvmeCore.c`, `.h`: controller commands, registers, queues, and TCBs.
- `AppleNvmeBlockCore.c`, `AppleNvmePrpCore.c`: block and scatter/gather logic.
- RTKit/SART/adoption cores: coprocessor lifecycle and warm handoff.
- `AppleNvmeTelemetry.h`: start and failure evidence.
- `tests/`: normal, sanitizer, race, ABI, dump, and package contracts.

The Windows path remains serialized/polling with one acknowledged completion;
fully concurrent tags and interrupt-driven completion are later performance
work. Physical write semantics remain part of the qualification boundary.

## Build and test

```sh
drivers/AppleNvme/tests/run-host-tests.sh
tools/driver build nvme
tools/driver verify nvme -- build/apple-nvme-readonly-stage
```

Core code is MIT-derived from m1n1 and cross-checked against Asahi's maintained
Apple NVMe implementation.
