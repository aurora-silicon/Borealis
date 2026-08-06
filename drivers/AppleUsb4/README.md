# AppleUsb4 — USB4/Thunderbolt host router for Apple silicon

Guest-side driver for the Apple ACIO complex: a Cortex-M3 coprocessor that
implements the Thunderbolt connection manager and exposes a USB4 Native Host
Interface (NHI), an IOMMU and protocol adapters to the SoC bus.

Status: **two pure cores implemented and host-tested; no driver shell yet; not
executed on hardware.** See "What is actually built" at the bottom — that
section is the honest one.

---

## The decision: bespoke driver, not inbox Windows USB4

This was the open architectural question, so here is the argument rather than
the conclusion.

Windows 11 does have a USB4 stack. The question is whether it can be pointed at
this hardware. There are four independent blockers, and **any one of them alone
is sufficient**. They are listed weakest-first, because the weakest is the one
people usually try to fix.

### 1. It is not a PCI device, and the inbox stack is PCI-enumerated

Microsoft's USB4 support binds to a host router discovered as a PCI function —
the USB4 Host Interface class code (base 0x0C, subclass 0x03, prog-if 0x40),
sitting under a PCIe root port, with its ACPI description hanging off that PCI
device. Every documented piece of the Windows Thunderbolt/USB4 surface (the
`_DSM` for force-power, the USB4 `_OSC` capability negotiation, the `TDMx`
device naming convention) presumes that shape.

Our NHI is `/arm-io/acio1` reg[0] — a bare MMIO block at 0xb01f00000, with 24
dedicated AIC interrupt lines and an Apple DART in front of it. It is not
behind a PCIe root port and has no configuration space.

Presenting it as PCI would mean writing a synthetic PCI config-space emulator
that fabricates a plausible USB4 host router — and that emulation would have to
be faithful enough for a closed-source driver, which is a bad bet. But suppose
we took it. Then:

### 2. The register layout is not the one that driver would program

The USB4 specification defines the host interface register layout and Intel
NHIs implement it. Apple's does not. Concretely, for the ring descriptor
blocks:

| | Intel / USB4 spec | Apple T8103 | **Apple T6020 (this machine)** |
|---|---|---|---|
| TX ring base | 0x00000 | 0x10000 | 0x10000 |
| RX ring base | 0x08000 | 0x80000 | 0x80000 |
| Per-ring stride | 0x20 | 0x20 | **0x4000** |
| Ring options | separate windows at 0x19800 / 0x29800 | desc + 0x10 | desc + 0x10 |
| Interrupts | MSI-X, with a vector allocation table | single 32-bit pair at 0xD0000 / 0xD0010 inside the NHI window | **a separate `reg` window** (reg[1], 0xb01db0000) |

The strongest evidence that this is a real obstacle is that **Linux hit it
too**. Its generic Thunderbolt core could not drive Apple silicon as written:
Sven Peter's port had to introduce a whole `tb_nhi_ops` indirection layer
(`ring_desc_base`, `ring_options_base`, `ring_request_irq`,
`ring_interrupt_active`, `ring_interrupt_mask`), de-PCI-fy `struct tb_nhi`, and
add two quirks (`QUIRK_RING_START_APPLE`, `QUIRK_NO_DMA_PORT`) before any of it
worked. A closed inbox driver offers no equivalent seam.

Note also that the T6020 column differs from the T8103 one. Linux's Apple
driver targets `apple,t8103-usb4-nhi` and would itself be wrong on this
machine. That is a measured fact, not a caution — see
`AppleUsb4NhiCore.h` for how the ADT window sizes pin it.

### 3. Nothing decodes until an RTKit coprocessor has been booted

Before any NHI register answers, this sequence must happen:

1. PMGR power domains driven through Apple's **logical** index remap
2. the Apple Type-C PHY driven into routed USB4/TBT mode
3. a CIO block init handshake
4. the Cortex-M3 released via `rc_base + 0x0c` bit 1
5. an **RTKit** mailbox negotiation over an `m3-mailbox-v2` block
6. a firmware-readiness poll
7. Apple ADT tunables applied to six separate fabric windows

An inbox USB4 driver knows about none of this. There is no ACPI method one
could hide it behind either: `_OSC`/`_DSM` negotiate capabilities, they do not
run a coprocessor boot. This step is also not theoretical — omitting it is what
took a synchronous external abort at `FAR 0xb01ac00a8` and rebooted the target
three times.

### 4. The cable has to be described to the router by us

Apple's host router carries a vendor-specific capability (`TB_VSE_CAP_APPLE`)
whose cable-info register must be written with a descriptor derived from the
CD3217/TPS6598x power-delivery contract — present, orientation, active,
link-training, 20 Gbps, legacy-adapter, TBT2/3 — before the router will carry a
tunnel. Nothing generic knows that register exists, and the information it
needs comes from a Type-C PD controller on an I²C bus that Windows also does
not know about.

### Conclusion

A bespoke driver is not a workaround here; it is the same conclusion the only
other OS to attempt this reached, for the same reasons. The design mirrors
Linux's split deliberately:

```
Linux                              This driver
-----                              -----------
thunderbolt.ko  (generic core)     AppleUsb4RouterCore / TunnelCore  (port)
thunderbolt_apple.ko (SoC glue)    AppleUsb4AcioCore / NhiCore
  apple_rtkit                        drivers/AppleRtkit    (exists)
  apple-dart                         drivers/AppleDart     (exists)
  apple-typec / tipd                 drivers/AppleTypeC    (task #18)
  AIC                                drivers/AppleAic      (exists)
```

Everything in the right-hand column below the line already exists in this
project. That is the second reason this is the right shape: the expensive
dependencies are already paid for.

---

## The cheaper thing to do first

There is a path to a working tunnelled device that needs **no guest driver at
all**, and it should be attempted before any of the above:

The host firmware brings the router up and statically programs one USB3 tunnel
before handing off. The tunnelled link comes back through the Type-C PHY's
pipehandler mux, lands on the ordinary DWC3/xHCI controller Windows already
drives, and the device enumerates as a plain SuperSpeed device on `XHC1`.

MEASURED: J414s has **no `usb-auss` node** — only `usb-drd{0,1,2}` — so the
tunnelled USB3 must return through the DWC3, and the mux design is correct for
this machine. (On T6050/J714s there *is* a separate `usb-auss` controller, and
this would not hold.)

What that path does **not** get you, and what this driver is ultimately for:

- hot-plug and unplug (nothing services the NHI after the guest launches)
- DisplayPort tunnelling
- PCIe tunnelling (three unused `apciec` complexes exist in the ADT)
- device authorization / security levels
- more than one tunnel, or any topology deeper than one hop
- XDomain host-to-host networking

So: static tunnel first for a cheap end-to-end proof, this driver for the
feature.

---

## What is actually built

Honest inventory. Nothing here has executed on hardware.

| Component | State |
|---|---|
| `AppleUsb4NhiCore.{c,h}` | **Implemented, host-tested.** Ring geometry, descriptor seed/parse, doorbells, PDF filters, interrupt index/bit mapping. Pure; no MMIO, no allocation. |
| `AppleUsb4AcioCore.{c,h}` | **Implemented, host-tested.** The full bring-up and teardown ordering as an ops-driven state machine, plus Apple's logical power-domain remap and the VSE cable-info encoder. Pure. |
| `AppleUsb4RouterCore.{c,h}` | **Moved here from Mu, host-tested.** Config-channel codec: packet encode/decode, CRC32C, reply discrimination, router configure state machine, switch capability walk including Apple's VSE. |
| `AppleUsb4TunnelCore.{c,h}` | **Moved here from Mu, host-tested.** Type5 hop encoder and the USB3 tunnel activation state machine. |
| DROM parse, TMU, CLx, XDomain, DP/PCIe tunnels | **Not started.** Generic USB4 spec behaviour; port from `drivers/thunderbolt/{eeprom,tmu,clx,xdomain,tunnel}.c`. |
| KMDF driver shell, INF, DART/AIC/RTKit binding | **Not started.** |

### Tests

```sh
sh tests/run-host-tests.sh
```

Builds each pure core with `-Wall -Wextra -Wpedantic -Wconversion -Werror` and
runs it, then repeats under ASan+UBSan when clang is available. The sanitizers
are the point rather than a bonus: this code computes DMA descriptors from
parsed hardware fields, and the failure mode for a wrong bound is reading
memory that belongs to something else.

The tests deliberately pin the things that are **silent** when wrong:

- the 0x4000 ring stride, checked against the measured `0x30004` PDF window
  size (`12 * 0x4000 + 4`). Ring 0 is identical under both strides, so a wrong
  stride would appear to work — which is the worst possible failure shape.
  Independently corroborated by the Mu core that came across in the same move:
  its `nhi_ring_desc(base, 3, tx)` is `base + 0x1c000` = `0x10000 + 3 * 0x4000`,
  and its `nhi_ring_irq_bit(2, 12, rx)` is bit 14 = `2 + 12`. Same stride, same
  TX-then-RX order, derived separately.
- TX-then-RX interrupt ordering, with an exhaustive check that all 24 indices
  are distinct and none is unclaimed.
- the logical power-domain remap in both its branches, including the 3-gate
  layout this machine never takes.
- ordering of the bring-up, and that teardown unwinds in strict reverse and
  only undoes what was actually done.
- that no RC-window access is issued before the block-init handshake — the
  MEASURED reboot.

---

## Provenance

- Linux `drivers/thunderbolt/apple.c` and `drivers/soc/apple/mailbox.c`,
  Asahi `sven/tbt-wip` @ `5265e38457df79188be2e13870192a1d488831ac`
- Linux `arch/arm64/boot/dts/apple/t8103.dtsi:1705-1790` (ACIO/NHI/mailbox
  resource layout)
- m1n1 `src/acio.h`, `src/acio_type5.c`, `src/acio_runtime.c` on branch
  `usb4-host` (T6020 register contract, BootKC-derived)
- The live J414s ADT capture, SHA-256
  `93d96b4a3ea736288278606b723f263361c6ae6c3d5c4f24f08f6f7a73f4b66e`
