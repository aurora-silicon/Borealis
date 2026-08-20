# Apple PCIe Root Complex Driver

ARM64 KMDF shell for Apple's PCIe root-complex controller, enumerated as
`ACPI\NTAS0012`. This directory holds a host-testable portable core plus a
KMDF integration shell; it is **not** a working driver yet — see "Status"
below.

## Provenance

`ApplePcieCore.c`/`.h` are copied verbatim (MIT SPDX header and every m1n1
line-citation comment intact) from the `apple-pcie-core` seam at
`~/Developer/WindowsASi/src/apple-pcie-core/`, itself ported from the
MIT-licensed m1n1 driver (`repos/m1n1/src/pcie.c`, `src/pcie.h`,
`src/types.h` for `BIT`/`GENMASK`/`FIELD_PREP`). Windows uses inbox PCIe over
ACPI MCFG where the host bridge is standard enough; this seam locks the
config-space and port-register address arithmetic an MCFG-describing
firmware layer and any Apple-specific port-bringup shim need to agree with
m1n1 on.

## What's portable and host-tested

`ApplePcieCore.c`/`.h` model **pure address/constant arithmetic only** — no
MMIO, no ADT, no PHY/link-training logic:

1. **ECAM config-address layout.** `ntasi_pcie_ecam_offset()` /
   `ntasi_pcie_ecam_address()` implement the standard PCIe ECAM encoding
   `offset = (bus << 20) | (dev << 15) | (fn << 12) | reg`, derived from two
   independent facts in `pcie.c` (the ADT-declared 256 MiB ECAM window size,
   and the `config_base += (1 << 15)` per-port advance at `pcie.c:804`).
   Bounds- and alignment-checked; rejects `uint64_t` overflow rather than
   wrapping.
2. **Port config-space / PHY register-block offset math.**
   `ntasi_pcie_port_config_offset()` (asserted equal to
   `ecam_offset(0, port, 0, 0)` for every port), `ntasi_pcie_phy_offset()`,
   `ntasi_pcie_phyip_offset()` — the per-port/per-PHY strides `pcie.c` uses
   (`PHY_STRIDE = 0x4000`, `PHYIP_STRIDE = 0x40000`, `MAX_PORTS = 8`,
   `MAX_PHYS = 4`).
3. **Pure register/bitfield constants** — `APCIE_PORT_LINKSTS`/`APPCLK`/
   `STATUS`/`RESET` (+ bits), T602X port-reset/MSI-map offsets, the PCIe
   capability registers (`LNKCAP`/`LNKCAP2`/`LNKCTL2` + `GENMASK` fields),
   and the DesignWare DBI registers (`PORT_LINK_CONTROL`,
   `LINK_WIDTH_SPEED_CONTROL`) and their lane-mode encodings.
4. **`ntasi_pcie_field_prep()`/`_field_get()`** — mirror m1n1's
   `FIELD_PREP`/`FIELD_GET`, exercised against the two live call sites that
   use them (max-link-width and max-link-speed programming).

Run the host tests with:

```sh
tests/run-host-tests.sh
```

The runner uses `-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror`
(matching `AppleSpiHid`'s runner) and repeats under Clang ASan/UBSan when
Clang is available. `ApplePcieCore.c`/`.h` compile clean under the full flag
set, including `-Wconversion` — no flag relaxation was needed.

## What's left to runtime — hardware-gated stubs

Everything below is live, stateful, hardware-timed behavior in `pcie.c` and
is intentionally **not** modeled by the portable core (mirrored from the
seam's own README):

- **ADT parsing** — which `reg`/`#ports`/`lane-cfg`/tunable properties exist,
  and reading each port's/PHY's *base address* out of a distinct ADT `reg`
  entry (`pcie_init_controller`, `pcie.c:240-393`). Only the arithmetic
  applied once a base is known (ECAM offset, PHY stride) is modeled.
- **PHY bring-up** — CLK0/CLK1 request/ack polling, PHY reset deassert,
  `APCIE_PHYIF_CTRL_RUN`, common-clock mode + reference-clock-ready polling
  (`pcie.c:429-527`).
- **Per-lane "fuse" trimming** — calibration bits read out of a fuse block
  and mask-written into PHY-IP registers (`pcie.c:105-471`).
- **Tunable application** — the ADT-driven `(offset, mask, value)` sequences
  applied throughout `pcie_init_controller`.
- **DART / IOMMU setup** — PCIe DMA is gated by DART; pure PTE math lives in
  `../AppleDart`'s `apple-dart-core` module, not here.
- **MSI mapping** — programming the 512-entry `APCIE_T602X_PORT_MSIMAP`
  table. Only the register *offset* is pinned in the core, not the
  programming loop.
- **Link training / LTSSM** — port-reset/idle polling, LTSSM-debug pokes,
  and the max-link-speed/-width negotiation writes. The core pins the
  register offsets and `FIELD_PREP` arithmetic those writes use, not the
  sequencing/polling.
- **Power management** — `pmgr_adt_power_enable`/`_disable_index` calls
  around PHY bring-up (see `../ApplePmgr`).

`ApplePcieEvtPrepareHardware` counts and logs the WDF memory/interrupt
resources, then returns `STATUS_NOT_IMPLEMENTED` because which
ACPI `_CRS` memory resource corresponds to ECAM vs. per-port/per-PHY register
blocks, the real port count, and interrupt/MSI assignment are all ADT-derived
facts this repo has no capture of. It does not map an unidentified range.

## Status

- **Host tests: passing.** `tests/run-host-tests.sh` builds and runs
  `ApplePcieCoreTests.c` against `ApplePcieCore.c` with strict warnings (and
  again under Clang ASan/UBSan when available).
- **KMDF build:** the source cross-builds as an ARM64 PE driver with the
  repository's clang-cl/WDK toolchain. The Visual Studio project can also be
  built from a Windows 11 WDK Developer Command Prompt:

  ```text
  powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
  ```

- **Hardware bring-up: not implemented.** `ApplePcieEvtPrepareHardware`
  intentionally returns `STATUS_NOT_IMPLEMENTED`; see "What's left to
  runtime" above.

This driver is not production ready.
