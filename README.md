# Aurora Silicon

Experimental Windows-on-Arm drivers and HAL extensions for Apple Silicon
systems.

> [!WARNING]
> This is research software. It is not production-ready, has not received a
> complete security review, and may crash Windows, corrupt data, or leave test
> hardware needing recovery. Use it only on systems and installations you can
> afford to lose. Keep verified backups and a known-good recovery path.

## Disclaimers

The software is provided without warranty. The contributors accept no
responsibility for damage, data loss, security issues, downtime, or other
consequences arising from its use.

Substantial parts of this repository were developed with assistance from large
language models. Hardware traces, host tests, code review, and repeatable builds
are used to validate that work, but they do not make it inherently safe or
correct. Treat every implementation as untrusted until it has been independently
reviewed and proven on the exact target configuration.

This is an independent experimental effort. It is not an official product of,
or supported by, Asahi Linux or the upstream NT-for-ASi project. Do not report
bugs produced by these experimental drivers to either project unless an
upstream maintainer explicitly asks for that information. Report them through
this repository or contact `djdev` or `rttdev` on Discord.

## About the project

Apple Silicon machines do not expose the standard PC hardware interfaces that
Windows normally expects. This repository explores the Windows drivers,
portable hardware-support code, and early-boot HAL extensions needed to bridge
that gap.

Implementations use clean, attributable sources wherever possible:

- Asahi Linux and upstream Linux for public hardware descriptions and behavior;
- upstream `m1n1` and the NT-for-ASi `m1n1_windows` work for firmware and
  hypervisor integration;
- public Arm, ACPI, UEFI, Microsoft Learn, WDK, and Windows Driver Samples
  documentation;
- Microsoft public symbols where exact Windows behavior must be understood; and
- traces captured from hardware owned by the project.

Leaked source, private Apple documentation, and material of uncertain
provenance are not acceptable inputs.

These drivers are only one layer of the complete boot stack. Depending on the
experiment, matching m1n1, Project Mu/UEFI, ACPI, Windows image, signing, and
boot-configuration changes may also be required.

## Current status

Development has covered multiple hardware targets, including M1 Pro and M2 Pro
systems, with preliminary testing also performed on M5 Pro hardware. M5 Pro is
currently unsupported because of an unresolved iBoot issue.

The experimental MacBook Air M5 target (`Mac17,3` / `J813`) has recorded
Windows installation and boot from the internal SSD, built-in keyboard and
trackpad input, and basic framebuffer display. The August 14, 2026 hardware
results are recorded in commits `c04f0ac` and `0b36f7b`; they qualify those
tested configurations, not every subsequent build. Accelerated graphics,
wireless, full power management and other laptop functions remain unfinished.
The N1 Control/DART and PCIe reset cores pass offline endpoint models and build
with the Windows bus driver and KMDF adapter. Mu ownership handoff and Windows
hardware qualification remain.
See [J813 Windows continuation](docs/j813-windows-bringup.md) and the
[N1 Windows status](drivers/AppleCentauriCommon/WINDOWS.md).

The drivers are developed and tested against specific hardware configurations.
We therefore cannot guarantee what will or will not work on other Apple Silicon
systems. Users should be prepared to understand and adapt the codebase for their
particular hardware, whether working independently or with assistance from an LLM.
Any LLM-assisted changes must still be reviewed, tested, and validated on the target device.

## Repository layout

> [!WARNING]
> Subject to change or refactoring at any time. Please refer to this guide for a general idea
> of the project structure, not as a bible. Each component's individual README is more authoritative
> and lists its build requirements and limitations.

| Path | Purpose |
| --- | --- |
| [`drivers/AicHal/`](drivers/AicHal/) | Windows ARM64 HAL-extension adapter for the native Apple interrupt controller. |
| [`drivers/`](drivers/) | Experimental Apple platform-driver cores and WDK projects. |
| [`tools/driver`](tools/driver) | Single driver build, package, verification, and host-test command. |
| [`tests/`](tests/) | Repository-level host-test entry points. |

## Building and testing

Use the single driver entry point for supported host operations:

```console
tools/driver list
tools/driver build usb-dwc3
tools/driver test usb-dwc3
tools/driver package usb-bot
tools/driver test all
```

`tools/driver list` reports which operations exist for each component. Drivers
without a native macOS recipe must be built from their Visual Studio project
with the WDK.

End-to-end build, boot, logging, recovery, and guest control are provided by
the sibling `auroradbg` project through the `abg` CLI. Target-specific launch
contracts live under [`targets/`](targets/); component documentation remains
next to the corresponding driver.

Windows driver and HAL-extension builds generally require:

- Visual Studio 2022 Build Tools or Visual Studio 2022;
- the Windows 11 SDK and WDK matching the component documentation;
- an ARM64 build environment; and
- an appropriate test-signing setup.

HAL-extension signing also requires credentials and
policy intended for HAL extensions; required certificates and Microsoft
binaries are not distributed here.

## Reporting problems

When reporting a reproducible problem, include:

- the exact Mac model and SoC;
- Windows build and image type;
- driver, firmware, and m1n1 commit IDs;
- package and payload hashes;
- the complete serial, hypervisor, and debugger logs; and
- the last known-good configuration.

Photos and symptoms are useful, but they do not replace logs. Avoid testing
multiple unrelated changes in one hardware boot when isolating a failure.

## Security

Do not deploy these drivers on a system containing irreplaceable or sensitive
data. Test signing, modified boot policy, private HAL interfaces, direct MMIO,
and early-boot instrumentation materially change the system's security and
failure model.

Please disclose suspected vulnerabilities privately to the repository
maintainers before publishing details. No response-time or remediation SLA is
offered for this research project.

## Licensing and provenance

The license of a particular file is defined by that file's SPDX identifier,
copyright notice, or the most specific accompanying license information. Do
not assume that every file has the same license.

New original work is generally MIT-licensed. Code copied or adapted from
GPL-licensed Linux or Asahi Linux implementations remains subject to the
applicable GPL terms. Hardware behavior and public register descriptions may
also be used for a documented clean implementation where license boundaries
require it.

Every imported or adapted change must retain attribution and record its source,
revision, original license, and whether it was copied, adapted, or independently
reimplemented. See [`LICENSES.md`](LICENSES.md) for the repository's detailed
licensing, provenance, and binary-distribution policy.

Microsoft and Apple binaries, certificates, firmware, and installation media
are not licensed for redistribution merely because this source repository can
interoperate with them.

## Contributing

Contributions should:

- use only clean and clearly attributable sources;
- preserve file-level licensing and provenance;
- identify the exact hardware and software version being targeted;
- include host tests for portable logic where practical;
- include reproducible hardware evidence for hardware claims; and
- clearly distinguish implemented behavior from assumptions or future work.

Until the project is ready for public upstream coordination, keep experimental
issues and discussions within this repository and the project's own channels.

## Credits and acknowledgements

- [Asahi Linux](https://asahilinux.org/) for its extensive Apple Silicon
  hardware enablement and public documentation.
- [NT-for-ASi](https://github.com/NT-for-ASi) for the Windows-on-Apple-Silicon
  firmware, hypervisor, and platform work that makes this research possible.
- [m1n1](https://github.com/AsahiLinux/m1n1), Project Mu, TianoCore, the Arm
  architecture documentation, and the public Microsoft Windows driver
  documentation and samples.
- Everyone contributing hardware time, traces, reviews, testing, and recovery
  work to this project.
