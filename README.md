# Aurora Silicon

Experimental Windows-on-Arm drivers, HAL extensions, and bring-up tooling for
Apple Silicon.

> [!WARNING]
> This is research software. It can crash Windows, corrupt data, or leave a
> test machine needing recovery. Use disposable installations, verified
> backups, and a known-good recovery path.

## Scope and status

Apple Silicon does not expose the standard PC interfaces Windows expects.
Aurora provides portable hardware cores, Windows drivers, ACPI/firmware
contracts, and diagnostics for closing that gap.

Support is target-specific. Hardware facts belong in `targets/<target>`, Mu
board packages, or explicit support tables; reusable code should select
capabilities rather than branch on a board name. A successful build or boot is
not proof that a driver is safe or complete.

The repository includes hardware-tested components, diagnostic-only drivers,
and design/host-test scaffolding. Each component README states its own level.
`drivers/README.md` defines the common status language.

This repository is one part of the boot stack. Matching m1n1, Project Mu,
ACPI, Windows image, signing, and boot configuration may also be required.

## Layout

| Path | Purpose |
| --- | --- |
| `drivers/` | Windows drivers and portable hardware cores |
| `drivers/AicHal/` | Native Apple interrupt-controller HAL extension |
| `umd/` | D3D11 user-mode display driver work |
| `gpu/` | AGX/Honeykrisp/DXVK integration |
| `auroradbg/` | `abg` build, boot, recovery, and guest-control service |
| `targets/` | Selected-machine manifests and launch contracts |
| `tools/driver` | Driver build/package/test entry point |
| `tests/` | Repository-level host contracts |

## Build and test

Use the shared driver command where a native recipe exists:

```sh
tools/driver list
tools/driver build usb-dwc3
tools/driver test usb-dwc3
tools/driver package usb-bot
tools/driver test all
```

Drivers without a macOS recipe require Visual Studio 2022, the matching
Windows SDK/WDK, ARM64 tools, and test signing. HAL-extension signing needs
credentials and policy that are not distributed here.

End-to-end firmware builds and supervised boots use `abg`. Select a target
explicitly with `AURORADBG_TARGET` or the ignored workspace `.env`; see
`targets/README.md` and `auroradbg/README.md`.

## Evidence and bug reports

Useful reports include:

- exact Mac model, SoC, and selected target;
- Windows build and image type;
- driver, Mu, and m1n1 commit IDs;
- package and payload hashes;
- complete serial/hypervisor/debugger logs; and
- the last known-good configuration.

Test one meaningful variable per hardware boot when isolating a failure.
Photos and symptoms help, but they do not replace logs.

## Provenance, licensing, and security

Acceptable inputs include Asahi/Linux sources, upstream m1n1/Mu work, public
Arm/ACPI/UEFI/WDK documentation, Microsoft public symbols, and traces captured
from project-owned hardware. Leaked source, private Apple documentation, and
material of uncertain provenance are not acceptable.

File SPDX headers and the most specific accompanying license control. New
original work is generally MIT; adapted GPL code remains under its applicable
terms. Every import must retain source revision, license, attribution, and the
copy/adaptation/reimplementation method. See `LICENSES.md`.

Test signing, modified boot policy, private HAL interfaces, and direct MMIO
change the system's security model. Do not use this stack on a machine holding
irreplaceable or sensitive data. Report suspected vulnerabilities privately
to the maintainers before publishing details.

Substantial work was produced with LLM assistance. Host tests, traces, review,
and reproducible builds reduce risk but do not make generated code trustworthy.

## Project relationship

Aurora is independent experimental work, not an official Asahi Linux or
NT-for-ASi product. Report Aurora failures here rather than to those projects
unless an upstream maintainer asks for them.

Thanks to Asahi Linux, NT-for-ASi, m1n1, Project Mu, TianoCore, and everyone
contributing hardware time, traces, recovery work, reviews, and tests.
