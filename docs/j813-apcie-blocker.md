# J813 APCIE — measurement report

This report preserves the earlier firmware/m1n1 baseline. Current Aura findings are recorded in [the 2026-11-06 held-reset DART diagnostic](validation/j813-n1-held-reset-dart-20261106.json): all seven selected gates and the public PHY/root prefix completed, with ANS/OCLA/PERST words unchanged, but the first read at the correct DART address `0x488000000` still stalled with SError. Thus the remaining N1 blocker persists beyond those initialization steps. No Windows N1 device, firmware boot or radio operation is qualified by that diagnostic.

Why no PCIe device can be enumerated on J813, what the existing evidence
actually establishes, and what must be true before any Centauri wireless work
can be tested. Companion to
[`drivers/AppleCentauriCommon/README.md`](../drivers/AppleCentauriCommon/README.md).

**Verdict, up front:** PCIe is genuinely down on J813 and it gates NVMe as well
as wireless. But the diagnosis recorded in Mu's own comment — "the APCIE block
is unpowered, so the PHY does not answer" — rests on an SError at an address
that **does not exist on J813**. Two independent address defects in
`AppleSiliconPciPlatformDxe` are visible by inspection, and both would produce
an abort on a perfectly healthy machine. The PMGR power-state evidence is
separate and does stand. The unpowered-block hypothesis is plausible but
**not established**, and the cheapest next step is to re-take the measurement
with J813's real addresses.

## 1. Scope, and how to read the evidence labels

Written 2026-08-12, from static inspection only. Nothing here was run on J813.

| Label | Means |
|---|---|
| **MEASURED** | Read directly out of J813's ADT, or out of source on the build host. |
| **UPSTREAM** | Read from Asahi Linux device trees — strong evidence about the SoC family, not a measurement of this machine. |
| **DERIVED** | Inference from the above, with the inputs shown. |
| **UNKNOWN** | Not established. Named so it stays named. |

Sources:

- J813 ADT: `OtherResources/IPSW-T8142-25G76/DeviceTree.j813ap.bin`.
- `mu/Platform/MacBookAir2026Pkg/MacBookAir2026.fdf:190-213`.
- `mu/Silicon/Apple/AppleSiliconPkg/Drivers/AppleSiliconPciPlatformDxe/AppleSiliconPciPlatformDxe.c`.
- `mu/Silicon/Apple/AppleSiliconPkg/Include/Drivers/AppleSiliconPciPlatformDxe.h`.
- `mu/Silicon/Apple/{T8142,T602X,T600X,T810X}FamilyPkg/*.dsc.inc`.
- `m1n1/src/pcie.c`.
- Asahi DTs under `linux/arch/arm64/boot/dts/apple/`.

## 2. The three standing facts

### 2.1 PCIe is compiled out of the J813 firmware

MEASURED. `MacBookAir2026.fdf` comments out `AppleSiliconPciPlatformDxe`, and
`PciHostBridgeDxe`, `PciBusDxe`, `ArmPciCpuIo2Dxe` and `NvmExpressDxe` are
already out. Only `NonDiscoverablePciDeviceDxe` plus the USB host controllers
remain. The recorded reason:

> `AppleSiliconPciPlatformDxeInitialize - PCIe RC base: 0x48C000000`
> `... device PHY base address is 0x48C084000`
> `[SError] FAR = 0x48C084004, L2C_ERR_ADR = 0x30050048C084004`

### 2.2 m1n1 does not recognise this PCIe controller

MEASURED. `m1n1/src/pcie.c:1266-1328` dispatches on `apcie,t8103`, `t6000`,
`t8112`, `t8122`, `t6030`, `t6020`, `t6031`, `t8132`, `t6040`, then falls
through to `printf("pcie: Unsupported compatible\n")`. J813's node is
`apcie,t8142` — **absent**, so `pcie_init()` refuses.

### 2.3 PMGR will not power the block

MEASURED, as recorded in the same comment: `pmgr_adt_clocks_enable("/arm-io/apcie")`
times out with the power-state register stuck at `actual=0 / target=0xf`.

DERIVED: something outside PMGR — a parent domain, a reference clock, or a
PMU/SMC step — is missing. This is the one piece of evidence that speaks
directly to power, and it is unaffected by §3.

## 3. The correction: 0x48C000000 is not a J813 address

MEASURED. J813's `/arm-io/apcie` apertures are:

| Index | Base | Size | Role |
|---|---|---|---|
| 0 | `0x1CB0000000` | `0x10000000` | ECAM / config |
| 1 | `0x27C000000` | `0x4000` | RC region |
| 2 | `0x27F000000` | `0x40000` | PHY block |
| 10 | `0x27F010000` | `0x4000` | port 0 PHY |
| 16 | `0x27F014000` | `0x4000` | port 1 PHY |
| 22 | `0x27F018000` | `0x4000` | port 2 PHY |

MEASURED: **no aperture anywhere in the J813 ADT falls in
`0x48C00_0000 .. 0x48CFF_FFFF`.** The address in the SError is not a J813
address at all.

UPSTREAM, for comparison — the RC region (`reg[1]`, `reg-names = "rc"`) of every
other Apple SoC in the Asahi tree: T8103/T8112 `0x680000000`, T600X
`0x591000000`, T602X `0x591000000`. `0x48C000000` matches none of them either.

MEASURED: `AppleSiliconPciPlatformDxe.c:403` derives the RC base with
`dt_node_reg(ApcieNode, 1, &RcRegionBase, NULL)` — apcie `reg` index 1 of
whatever device tree it is handed. Given J813's ADT that call yields
`0x27C000000`.

DERIVED: the quoted log cannot have come from a run that was reading J813's
device tree. Either it was captured on a different machine and pasted into the
J813 file, or the DXE was handed a device tree that did not describe J813.
**UNKNOWN** which. Either way the SError is not evidence that J813's PHY at
`0x27F01_0000` fails to answer.

### 3.1 A second defect, independent of the first

MEASURED. `AppleSiliconPciPlatformDxe.c:160`:

```c
PciePortInfo->DevicePhyBaseAddress =
    PcieComplex->RcRegionBase + CORE_PHY_DEFAULT_BASE(PciePortInfo->DevicePortIndex);
```

with, from the header at line 52:

```c
#define CORE_PHY_DEFAULT_BASE(port)  (0x84000 + 0x4000 * (port))
```

DERIVED: even with the correct RC base, this computes port 0's PHY at
`0x27C000000 + 0x84000 = 0x27C084000`. J813's port 0 PHY is at `0x27F010000`.
The offset model — PHY as a fixed displacement from the RC region — describes
the older SoCs but **not T8142**, where the PHY apertures are separate `reg`
entries roughly `0x3000000` above the RC region.

MEASURED, a third, smaller mismatch: the port loop at line ~409 is
`for (UINT32 i = 0; i <= 3; i++)`, i.e. four ports. J813's apcie node declares
`#ports = 3`.

DERIVED: any of these three alone is sufficient to fault on a healthy machine.
Touching `RcRegionBase + 0x84000` on J813 lands at `0x27C084000`, which is
`0x80000` past the end of the `0x4000`-long RC aperture — unmapped, and exactly
the shape of fault that was observed.

### 3.2 What is already correct

MEASURED: `T8142FamilyPkg.dsc.inc:170` sets
`PcdPciExpressBaseAddress|0x1cb0000000`, which matches J813's ADT ECAM exactly.
The ECAM half of the port is right; the RC/PHY half is what is wrong.

## 4. Consequence for the Centauri plan

The Centauri part is a PCIe endpoint behind `apcie` port 0. Until a root port
exists, nothing about it can be measured: no config read, no BAR, no ACIPC
register, no firmware load. Every claim in
[`drivers/AppleCentauriCommon/README.md`](../drivers/AppleCentauriCommon/README.md) and
[`drivers/AppleCentauriCommon/PROTOCOL.md`](../drivers/AppleCentauriCommon/PROTOCOL.md) is
therefore derived from artifacts, and none may be promoted to MEASURED-on-J813
until this is resolved.

`drivers/ApplePcie` is not the gap. It is a 958-LoC scaffold whose own README
says it is "not a working driver yet": it models ECAM and PHY-stride arithmetic
and is host-tested, with ADT parsing, PHY bring-up, fuse trimming, tunables,
DART and link training all left as stubs. It binds to `ACPI\NTAS0012`, and
MEASURED: `NTAS0012` appears nowhere outside that driver's own directory — no
DSDT on any platform publishes it, J813's included.

## 5. Ordered next steps

Cheapest and most informative first. Steps 1–3 are static or m1n1-side and do
not require touching the Windows stack.

1. **Re-take the failing measurement with J813's real addresses.** Read
   `0x27F010000` (port 0 PHY) and `0x27C000000` (RC) from m1n1 over the proxy.
   If they abort, the unpowered-block hypothesis is supported for the first
   time. If they read, §2.1 was a wrong-address bug and the diagnosis changes
   entirely. **This is the single highest-value experiment available.**
2. **Fix the PHY address derivation** in `AppleSiliconPciPlatformDxe` to take
   port and PHY bases from the ADT `reg` entries rather than
   `RcRegionBase + CORE_PHY_DEFAULT_BASE(port)`, and bound the port loop by
   `#ports`. Required regardless of how step 1 turns out.
3. **Teach `m1n1/src/pcie.c` about `apcie,t8142`.** Until `pcie_init()` accepts
   the compatible, m1n1 cannot be used to explore or to power the block, which
   removes the best instrument available.
4. **Establish the power sequence.** `/arm-io/apcie` lists
   `power-gates = [76, 74, 109, 110, 144, 152, 155, 156]`. The bridge's own
   control functions are named in the ADT: `function-reset` and
   `function-warm_reset` both call `smc-pmu` `pKW4`, `function-perst` is
   `gpio0` pin 192, `function-clkreq` is pin 164, and `function-pcie_port_control`
   is the apcie node's `PrtC`. `AppleCentauriManager` shows the sequence macOS
   uses: warm reset, check the error-detect line, retry once, then fall back to
   a long reset ("Error detect high after second warm reset. Falling back to
   long reset").
5. **Only then** describe a PCI root bridge in the J813 DSDT and re-enable
   `PciHostBridgeDxe` / `PciBusDxe`.

## 6. Honest status summary

| Claim | State |
|---|---|
| PCIe is disabled in the J813 firmware build | **MEASURED.** Not in dispute. |
| m1n1 rejects `apcie,t8142` | **MEASURED.** Not in dispute. |
| PMGR cannot bring the apcie power domain up | **MEASURED**, and independent of the address defects. The strongest evidence that something real is missing. |
| "The APCIE block is unpowered, so the PHY does not answer" | **Plausible but NOT established.** The SError cited in support is at `0x48C084004`, an address that does not exist on J813. |
| `AppleSiliconPciPlatformDxe` computes the wrong PHY address on T8142 | **MEASURED** by inspection: `RC + 0x84000` vs the ADT's separate PHY apertures. Not yet observed failing on hardware with the correct RC base, because that run has not happened. |
| The port loop over-runs `#ports` | **MEASURED** by inspection. Minor. |
| ECAM base for T8142 | **MEASURED correct** already. |
| Which SoC `0x48C000000` belongs to | **UNKNOWN.** It matches no Apple PCIe RC base in the Asahi tree. |
| Whether fixing the addresses makes PCIe work | **UNKNOWN.** Step 1 answers it. |
