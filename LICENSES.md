# Licensing and provenance policy

This project combines ideas and, eventually, selected code from multiple
upstreams. A repository-level license is not permission to ignore a more
specific file header.

## Inspected upstreams

| Upstream | Pinned revision | Repository-level license | Important qualification |
| --- | --- | --- | --- |
| Asahi `m1n1` | local `a9d3198e84350eb9857b9b78e8fd7a75e266b4f7` | MIT | Preserve existing file notices and local patch provenance. |
| NT-for-ASi `m1n1_windows` | `b79122508fb45d448eb144153c3ea400b4e3c8b3` | MIT | New files use MIT, BSD-2-Clause-Patent-or-MIT, and MIT-or-BSD-3-Clause forms. Preserve the exact SPDX expression per file. |
| NT-for-ASi Apple Silicon Project Mu | `bfe3e9d24e983b57749a3159acba077ef4f79f07` | BSD-2-Clause at top level | `AppleDartIoMmuDxe`, `AppleEmbeddedGpioControllerDxe`, `AppleSiliconPciPlatformDxe`, and `AppleUsbTypeCBringupDxe` contain conjunctive GPL obligations; Mu/Tiano submodules carry their own licenses. Audit the exact FD composition. |
| Asahi U-Boot | `3b233f59d0b6b57eae5add46a6fa7787ea11388e` | GPL-2.0+ project | Keep U-Boot as a separate firmware artifact; do not copy its implementation into permissive or proprietary components without review. |
| Linux/Asahi drivers | per future source lock | GPL-2.0 family | Hardware behavior is a reference. Reimplement cleanly when the destination license is incompatible. |
| Microsoft Windows ISO/WDK | exact Microsoft distribution terms | Proprietary | Do not redistribute Microsoft binaries through this source tree. Record hashes and obtain media/tools from Microsoft. |
| Asahi `macvdmtool` | `b22ae518be4a8024fa82fd4309ce1510c2025aec` | Apache-2.0 | `auroradbg/native/vdm/apple_hpm_lib.h` is adapted from `AppleHPMLib.h`; `hpm_recover_reboot.cpp` derives the fixed HPM operation from `main.cpp`. Retain `auroradbg/native/vdm/NOTICE`. |

The code-level evidence behind this table is in
[`docs/prior-art.md`](docs/prior-art.md). This is an engineering policy, not
legal advice.

## Required provenance for every imported or adapted change

Each patch must record:

- upstream repository URL and exact commit;
- original file path and SPDX header;
- whether code was copied, adapted, or cleanly reimplemented from documented
  behavior;
- destination file and license;
- retained copyrights/notices;
- any generated inputs, including ACPI source and platform data;
- reviewer conclusion on license compatibility.

Do not copy GPL Linux or GPL-conjunctive Project Mu driver code into m1n1,
Windows drivers, or another differently licensed component. Register layouts,
public bindings, and observed behavior can guide a clean implementation, but
the clean-room boundary must be documented.

The NT-for-ASi vGIC implementation declares a permissive license but says it
was inspired by Linux KVM. Before copying it into a deliberately GPL-clean
m1n1 history, perform a provenance/diff review. If that standard cannot be met,
implement the GICv3 behavior from Arm specifications and target traces without
consulting or line-copying KVM.

## Binary distribution gate

Before distributing an m1n1 payload, Project Mu FD, U-Boot image, Windows
driver, or combined bundle:

1. generate an inventory of every linked object and embedded data file;
2. map each item to its source commit, license, and notice;
3. satisfy corresponding-source and notice obligations;
4. exclude Microsoft installation files and Apple proprietary firmware unless
   redistribution rights are established;
5. publish artifact hashes separately from third-party binaries when possible.

No current document claims that a combined distributable firmware image has
passed this gate.
