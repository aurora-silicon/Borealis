# Apple N1 (Centauri) wireless — architecture

Target: **J813 = MacBook Air 13" (Mac17,3), M5, T8142**. This is the
architecture document for the Wi-Fi and Bluetooth part on that machine, and the
place its addresses, PCI identity, transport and firmware facts are cited.

**A note on the name.** Apple markets this part as **N1**. Every machine-readable
artifact — the ADT, the kernelcache, the shipping drivers, the firmware — calls
it `centauri`, `proxima` or `t2026` instead, and the string "N1" appears in none
of them. This directory is named for the *driver* convention (`AppleCentauri*`,
matching `AppleCentauriAlpha`/`Beta`/`Control` on the macOS side), so grep for
`centauri` when searching Apple's artifacts and for `AppleCentauri` when
searching this tree. "N1" is the human name; it is not a search term.

## 0. What is in this directory

`AppleCentauriCommon` is a shared-library directory in the mould of
`../AppleBcmCommon` — no `.inx`, no `.vcxproj`, no driver code **yet**. It
currently holds the research that a driver has to be built on:

| File | Contents |
|---|---|
| `README.md` | This document: the part, its three PCIe functions, bus topology, firmware, and the mapping onto Windows. |
| [`PROTOCOL.md`](PROTOCOL.md) | The ACIPC transport reference: register maps, doorbells, exec stages, ring inventory. |
| [`FIRMWARE.md`](FIRMWARE.md) | The FTAB firmware container: layout, the 81 sub-images, and the policy on the bytes. |

Related, living elsewhere because they follow existing conventions:

| Path | Why it is there |
|---|---|
| `../../docs/j813-apcie-blocker.md` | Cross-cutting — PCIe gates internal NVMe as well as wireless, so it is not a wireless document. |
| `../../tools/extract-j813-centauri-firmware.py` | `tools/` is flat by convention. |
| `../../tools/decode-centauri-acipc-plist.py` | Same. |
| `../../tests/test_j813_centauri_firmware_manifest.py` | Repo-level pytest contract tests live in `tests/`. |
| `../../tests/test_j813_centauri_acipc_contract.py` | Same. |

When code starts, the expected shape mirrors the Broadcom trio exactly:
`AppleCentauriCommon` (this directory — ACIPC transport, DART client, ring
plumbing), `AppleCentauriBluetooth` (BTHX upper edge), `AppleCentauriWifi`
(WifiCx upper edge).

**Verdict, up front:** J813's radio is **not** Broadcom. It is an Apple-designed
combo part — ADT node name `centauri`, silicon part number `t2026`, Wi-Fi
chipset string `proxima` — presenting **three PCIe functions** behind
`apcie` port 0. The existing `drivers/AppleBcmWifi` and
`drivers/AppleBcmBluetooth` target BCM4387/4388 on J414s and **do not apply to
this part**; their upper edges (WifiCx, BTHX) and their support libraries
(`AppleBcmCommon`, `AppleDart`) do. The transport is a documented Apple
protocol called **ACIPC**, and macOS ships a machine-readable description of it,
so the transport layer needs transcription, not reverse engineering. Nothing can
be tested yet: **APCIE does not come up on J813** — see
[`docs/j813-apcie-blocker.md`](../../docs/j813-apcie-blocker.md).

## 1. Scope, and how to read the evidence labels

Written 2026-08-12. Everything below was read from the artifacts listed in §1.1
on the build host, or decoded out of J813's own Apple Device Tree. **No claim
here was measured on J813 hardware** — the machine cannot enumerate the part
(§7), so nothing has been exercised against it.

| Label | Means |
|---|---|
| **MEASURED** | Read directly on the build host, or decoded out of J813's own ADT / the J813 IPSW. |
| **UPSTREAM** | Read from Asahi/m1n1 source. Strong evidence, not a measurement of *this* machine. |
| **DERIVED** | Arithmetic or inference from the above, with the inputs shown. |
| **UNKNOWN** | Not established. Named so it stays named. |

### 1.1 Sources, all read at the paths below on the build host

- J813 ADT: `OtherResources/IPSW-T8142-25G76/DeviceTree.j813ap.bin`
  (423,660 bytes, 503 nodes), decoded with `m1n1/proxyclient/m1n1/adt.py`.
- J813 IPSW: `OS Images/apple/UniversalMac_26.6.1_25G76_Restore.ipsw`
  (macOS 26.6.1 / 25G76), `BuildManifest.plist` j813ap identity.
- J813 kernelcache:
  `OtherResources/IPSW-T8142-25G76/kernel/kernelcache.release.mac17g.decompressed/`
  (Mach-O arm64e, 398 kexts).
- macOS 27.0 build 26A5388g on the build host (an **M3 Max**, Mac15,9 — not an
  M5), which ships the Centauri drivers even though it has no Centauri part:
  - `/System/Library/DriverExtensions/AppleCentauri{Alpha,Beta,Control}.dext`
  - `/System/Library/Extensions/AppleCentauriManager.kext`
  - `/System/DriverKit/System/Library/PrivateFrameworks/AirshipDK.framework/`
  - the DriverKit shared cache at
    `/System/Volumes/Preboot/Cryptexes/OS/System/DriverKit/System/Library/dyld/dyld_shared_cache_arm64e`
    (66 images).

Host-version caveat, stated once and applying throughout: the host is macOS
**27.0**, the J813 IPSW is macOS **26.6.1**. Host binaries were used where they
were the fast path; the ADT, kernelcache and firmware facts all come from the
J813 IPSW itself.

## 2. Identity

MEASURED, J813 ADT and the macOS dext `IOPCIMatch` properties.

| Fact | Value | Source |
|---|---|---|
| ADT node | `/arm-io/centauri`, `device_type = "centauri"` | ADT |
| Wi-Fi chipset string | `proxima` | ADT `/product:wifi-chipset` |
| Silicon part number | `t2026` | `AirshipDK` plists; IPSW firmware path `t2026macG1` |
| Firmware build | `256.2708120003000000.4385 \| 25.6.0.0 \| date:2026 7 11 \| chip_revision_b0` | FTAB `bver` tag |
| BT feature flags | `bluetooth-le = 1`, `bluetooth-lea2 = 1` | ADT `/product` |

### 2.1 The three PCIe functions

MEASURED. All three sit under `/arm-io/apcie/pci-bridge0`, each with
`device_type = "pcie-device"` and its own `iommu-parent`.

| ADT node | Unit | Role | PCI IDs | DART mapper |
|---|---|---|---|---|
| `centauri-control` | `00000000` | management, coex, system events | `106b:1900`, `106b:1901` | `mapper-apcie0-control` |
| `centauri-alpha` | `00000001` | **Wi-Fi** | `106b:1902` | `mapper-apcie0-alpha` |
| `centauri-beta` | `00000002` | **Bluetooth** | `106b:1903`, `106b:1181` | `mapper-apcie0-beta` |

Vendor `0x106b` is Apple. The IDs come from the `IOPCIMatch` keys of the three
dexts; `AppleCentauriManager.kext` matches `0x1900106b` plus the ADT property
`centauri-builtin`, which `pci-bridge0` carries.

Function roles are confirmed independently by the ADT: `centauri-alpha` has
`local-mac-address = "macaddr/wifiaddr,syscfg/WMac/6,zeroes/6"` and
`network-interface-unit-en`; the separate `/arm-io/bluetooth` node
(`device_type = "bluetooth"`, `transport-encoding = 9`) carries
`local-mac-address = "macaddr/btaddr,syscfg/BMac/6,zeroes/6"`. Both MAC
addresses are read from **syscfg** keys `WMac` and `BMac`, not from the part.

For a Windows INF the hardware IDs are therefore:

```
PCI\VEN_106B&DEV_1900   PCI\VEN_106B&DEV_1901   ; control
PCI\VEN_106B&DEV_1902                           ; Wi-Fi
PCI\VEN_106B&DEV_1903   PCI\VEN_106B&DEV_1181   ; Bluetooth
```

UNKNOWN: subsystem IDs and revision, and whether the two Control and two
Bluetooth IDs are stepping variants or role variants. Nothing read so far
distinguishes them.

### 2.2 The `/arm-io/centauri` node

MEASURED. Separate from the PCIe functions, this node carries the platform's
RF and thermal policy for the part:

| Property | Value / meaning |
|---|---|
| `wifi-antenna-sku-info` | `syscfg/WSKU` — antenna SKU read from syscfg |
| `wifi-rfem-info` | `syscfg/RFEM` — RF front-end module identity |
| `function-error_detect` | GPIO pin 45, arg `0x100` — the error/attention line |
| `function-sac` | `SACC` — slow adaptive clocking control |
| `wifi_power_bo_{2g,5g}_table` + `_temp_threshold` | thermal power-backoff tables, both thresholds 65 |
| `wifi_duty_cycle_table` + `_temp_threshold` | duty-cycle throttle, threshold 85 |
| `wifi_volt_{hi,lo}_threshold` | voltage guard band |

DERIVED: a driver that ignores these will still associate, but will not respect
Apple's thermal or voltage backoff policy. They are a correctness concern for
sustained throughput, not for bring-up.

## 3. Bus topology

MEASURED, `/arm-io/apcie` (`compatible = "apcie,t8142"`, `device_type = "pci"`,
`#ports = 3`).

| Role | Base | Size |
|---|---|---|
| ECAM / config space | `0x1_CB00_0000_0` → `0x1CB0000000` | `0x1000_0000` (256 MiB) |
| RC region (`reg[1]`) | `0x2_7C00_0000` | `0x4000` |
| Port/PHY blocks | `0x2_7F00_0000`, `0x2_7F01_0000`, `0x2_7F01_4000`, `0x2_7F01_8000`, `0x2_7E00_0000`, `0x2_7D04_4000`, … | see `reg[2..25]` |
| Port 0 aperture group | `0x2_7802_8000` (`0x8000`), `0x2_7803_C000`, `0x2_7802_4000`, `0x2_7804_8000`, `0x2_7804_4000` | — |
| Port 1 / Port 2 | same layout at `0x2_7902_xxxx` / `0x2_7A02_xxxx` | — |

Interrupts `1462`, `1471`, `1480` (one per port). MSI doorbell `0xFFFF_F000`,
`msi-vector-offset = 1741`, 96 vectors at the complex, 32 at `pci-bridge0` with
`msi-vector-base = 0`.

`PcdPciExpressBaseAddress` in
`mu/Silicon/Apple/T8142FamilyPkg/T8142FamilyPkg.dsc.inc:170` is already
`0x1cb0000000` — MEASURED to match the ADT ECAM exactly. That part of the UEFI
port is correct.

### 3.1 Bridge control functions

MEASURED, `/arm-io/apcie/pci-bridge0`. These are the levers a bring-up must
pull, and they are named callbacks into other ADT nodes, not registers:

| Property | Target | Meaning |
|---|---|---|
| `function-perst` | `gpio0` pin **192** | PERST# |
| `function-clkreq` | `gpio0` pin **164** | CLKREQ# |
| `function-reset` | `smc-pmu` `pKW4`, args `(0x67554553, 0x800000)` | long reset |
| `function-warm_reset` | `smc-pmu` `pKW4`, args `(0x62726569, 0x1000000)` | warm reset |
| `function-pcie_port_control` | `apcie` `PrtC` | port enable |
| `function-dart_request_sid` / `_release_sid` | `dart-apcie0` `SReq` / `SRel` | **dynamic** stream-ID allocation |
| `function-dart_force_active` / `dart_self` | `dart-apcie0` `Fact` / `Self` | DART activation |

Also present: `manual-enable`, `keep-root-port-on`,
`terminate-missing-endpoint`, `maximum-link-speed = 3` (Gen3),
`t-refclk-to-perst = 100`, `perst-to-config = 100`.

DERIVED, and important for anyone porting the J414s work: the three Centauri
functions' DART mappers carry **no fixed `reg`** (no hard-coded stream ID) —
only `vm-force`. Stream IDs are requested at runtime through
`function-dart_request_sid`. This differs from the BCM4388 path, where m1n1
installs a fixed RID2SID mapping (`m1n1/src/pcie.c`,
`BCM4388_WIFI_RID2SID 0x80010100`). The J414s handoff design does not carry
over unchanged.

### 3.2 DART

MEASURED, `/arm-io/dart-apcie0`.

| Property | Value |
|---|---|
| Base / size | `0x2_7800_0000` / `0x2_0000` |
| Compatible | `dart,t8110` |
| Interrupt | `1463` |
| Stream IDs listed | `0x10`, `0x11`, `0x12` (16, 17, 18); `sid-count = 19` |
| Page size | 16 KiB |
| VM window | base `0x100_0010_0000`, size `0x3FE0_0000` |
| Mappers | `-control`, `-alpha`, `-beta` (no `reg`), `-piodma` (`reg = 17`) |

`dart,t8110` is the variant `drivers/AppleDart` already implements
(`AppleDartT8110DomainCore.c`, `AppleDartT8110HandoffMmioCore.h`) and that
`m1n1/proxyclient/m1n1/hw/dart8110.py` drives. That code is directly reusable.

## 4. Transport: ACIPC

The three functions all speak `acipc` — Apple Converged IPC — version `0x300`.

**Apple ships the interface description.** MEASURED:
`/System/DriverKit/System/Library/PrivateFrameworks/AirshipDK.framework/`
contains `t2026-CentauriControl.plist`, `t2026-CentauriAlpha.plist`,
`t2026-CentauriBeta.plist` (plus `_AlphaPrimeFPGA` / `_BetaPrimeFPGA`
pre-silicon variants). Each gives the BAR-relative register map, doorbell
layout and mode, exec-stage enumeration, and every transfer ring with its id,
size, footer sizes and doorbell selector.

Full tables are in [`PROTOCOL.md`](PROTOCOL.md).
Regenerate them with:

```sh
python3 tools/decode-centauri-acipc-plist.py --format report
python3 tools/decode-centauri-acipc-plist.py --format header --out build/j813-centauri/ntasi_centauri_acipc.h
```

**Consequence for effort:** the transport layer is specified, not secret. What
is *not* specified is the meaning of the messages carried on the Wi-Fi rings —
that is the genuine reverse-engineering cost, and it lands entirely on the
Wi-Fi side (§6.2).

## 5. Firmware

MEASURED. The J813 IPSW BuildManifest resolves **all 34 `Wireless1,*`
components** for the j813ap identity to one payload,
`Firmware/t2026macG1/Release/ftab.bin` — a direct zip entry, 34,108,536 bytes,
SHA-256 `97b6ad3f…0ce1f4`. No DMG mount or restore expansion is needed.

It is an Apple FTAB container with 81 sub-images: `rkos` (the coprocessor's
RTKit OS), `aciw`/`acib` (the Wi-Fi and Bluetooth ACIPC firmware), per-band
MAC and PHY images, Bluetooth PHY images, scan images, manufacturing and trim
variants, 18 regulatory power tables, and a nested load map. Layout, the full
tag table and the extraction policy are in
[`FIRMWARE.md`](FIRMWARE.md).

MEASURED negative: there is **no** Centauri firmware in `/usr/share/firmware`
on the build host — that directory holds Broadcom blobs only. Asahi's
`asahi_firmware/{wifi,bluetooth}.py` understands `.trx`/NVRAM layout and does
not apply.

## 6. Mapping onto Windows

### 6.1 Bluetooth — `centauri-beta` → BTHX

The Beta function's ring set is close to a one-to-one match for the Windows
Bluetooth transport DDI. MEASURED, 15 rings, ids 1–15, doorbell selector equal
to ring id:

| Ring | id | Footer (tx/rx) | Maps to |
|---|---|---|---|
| `hci-tx` / `hci-rx` | 1 / 7 | 260 / 260 | HCI command + event |
| `acl-tx` / `acl-rx` | 2 / 8 | 2592 / 2592 | ACL data |
| `sco-tx` / `sco-rx` | 3 / 9 | 724 / 724 | SCO audio |
| `le-tx` / `le-rx` | 4 / 10 | 256 / 256 | Apple LE channel |
| `lea-tx` / `lea-rx` | 5 / 11 | 260 / 268 | LE Audio |
| `lla-tx` | 6 | 1024 | Apple low-latency audio |
| `lmp-rx` | 13 | 260 | Link Manager Protocol trace |
| `tsi-tx` / `tsi-rx` | 14 / 15 | 1304 / 1304 | time-sync |
| `debug-rx` | 12 | 1024 | firmware debug |

`drivers/AppleBcmBluetooth` already implements the BTHX transport-miniport
model — it publishes a static `MS_BTHX_BTHMINI` child PDO and answers BthMini's
`GET_VERSION`/`SET_VERSION`/`QUERY_CAPABILITIES`. That upper edge is reusable
essentially unchanged; only the transport underneath it changes. HCI/ACL/SCO
are standard and carry standard packets; `le`/`lea`/`lla`/`tsi`/`lmp` are Apple
extensions with no Windows consumer and can be left unserviced at first.

### 6.2 Wi-Fi — `centauri-alpha` → WifiCx

MEASURED, 11 rings:

| Ring | id | Size | Doorbell |
|---|---|---|---|
| `cmd-request` / `cmd-response` | 1 / 2 | 64 / 192 | `ringdb-control` |
| `events` | 3 | 96 | `ringdb-control` |
| `management` | 4 | 192 | `ringdb-control` |
| `hw_debug` / `fw_debug` | 5 / 6 | 16 / 128 | `ringdb-control` |
| `data-rx` / `data-rx-llw` | 12 / 13 | 2048 / 2048 | `ringdb-data-rx` |
| `monitor` | 14 | 256 | `ringdb-data-rx` |
| `eapol` | 24 | 2048 | `ringdb-data-tx` |
| `data-tx` | 25 | 2048 | `ringdb-data-tx` |

Command/response + events + separate tx/rx data rings is exactly the shape
WifiCx expects, and `drivers/AppleBcmWifi` already carries a NetAdapterCx 2.5 +
WifiCx 1.2 upper edge with a WDI TLV dispatch layer
(`AppleBcmWifiWdi.c`). The framing therefore ports; the **command set does
not**. Apple's Wi-Fi command vocabulary on `cmd-request` is proprietary and has
not been decoded. Translating it to WDI TLVs is the single largest piece of
work in this whole effort, and it cannot be shortcut by the plists.

DERIVED effort ordering: Control → Bluetooth → Wi-Fi. Control brings the part
up and owns coex; Bluetooth is a small, well-understood delta on top; Wi-Fi is
a research project of its own.

### 6.3 What is reusable, concretely

| Component | Reuse |
|---|---|
| `drivers/AppleDart` | **As-is.** `dart,t8110` is already implemented; only SID acquisition changes (dynamic, §3.1). |
| `drivers/AppleBcmCommon` | **Mostly as-is.** DART client ABI, MSI diag, interrupt diag. `AppleBcmRing.*` is Broadcom msgbuf-shaped and does not port. |
| `drivers/AppleBcmBluetooth` | **Upper edge as-is**, transport replaced. |
| `drivers/AppleBcmWifi` | **Upper edge as-is**, transport and command layer replaced. |
| Build / sign / package / WinPE-inject chain | **As-is.** `tools/internal/driver/build-apple-*-macos.sh`, the `.cdf` + QEMU-makecat + osslsigncode flow, the `hivexsh` Enum-seed injection. |
| `drivers/ApplePcie` | Scaffold only; see §7. |

## 7. Why none of this can be tested yet

APCIE does not come up on J813. No PCIe root port exists in UEFI or Windows, so
no Centauri function can be enumerated by anything. The J813 DSDT
(`mu/Platform/MacBookAir2026Pkg/AcpiTables/DSDT.asl`) publishes `XHC0`, `XHC1`,
`COM0` and ten CPUs, and no PCI root bridge.

That blocker, its three independent measurements, and a correction to the
diagnosis recorded in Mu's own comment are documented separately in
[`docs/j813-apcie-blocker.md`](../../docs/j813-apcie-blocker.md). It gates NVMe as well as
wireless, so it is not a wireless-specific cost.

## 8. Honest status summary

| Layer | State |
|---|---|
| Part identification | **Established.** Three PCIe functions, IDs, roles, DART mappers, GPIO/SMC control functions — all read from J813's own ADT and the shipping macOS drivers. |
| ACIPC transport contract | **Established, from Apple's own description.** Register map, doorbells, exec stages, ring inventory for all three functions. Transcribed by `tools/decode-centauri-acipc-plist.py`; not yet validated against silicon. |
| ACIPC state machine | **Structure recovered**, from `AirshipDK` C++ symbols and one decompiled function. Class decomposition, the exec-stage/ipc-stage transition, and the handshake vocabulary are known. Exact `ipc_status` values are **UNKNOWN**. |
| `context_info` structure layout | **UNKNOWN.** The register that points at it is known; the struct it points to is not. |
| Firmware container | **Established.** Extracted, parsed, 81 sub-images hashed, load map decoded, 34/81 tags correlated or identified. |
| Wi-Fi command set | **UNKNOWN.** Not started. The largest remaining unknown. |
| Bluetooth HCI framing | **DERIVED** from ring names and footer sizes. Plausible and consistent, but no packet has been observed. |
| Anything on J813 hardware | **Not run.** Blocked on APCIE (§7). |
| Windows driver code | **None written.** This phase is documentation only. |
