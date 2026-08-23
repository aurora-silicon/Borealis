#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Host-testable evidence verifier for the J414s (M2 Pro, T6020) SD card
# reader ADT contract. This is NOT a driver and NOT hardware-touching: it
# only parses an already-captured ADT binary and asserts the facts this
# repo's investigation established, so a future ADT recapture (this
# machine, a sibling j416s, or a later firmware rev) can be checked for
# regression with one command instead of a manual re-derivation.
#
# Ground truth this checks against (see README.md "Evidence" section for
# full provenance):
#   - /arm-io/apcie/pci-bridge1/pcie-sdreader is a pcie-device with Genesys
#     Logic GL9755 (`gl9755-*`) tunables -- the SD card reader is a
#     standard PCIe SDHCI 4.0 device (PCI VID:DID 17AA... no: 17A0:9755),
#     not Apple-custom silicon.
#   - It sits behind apcie-port 1 (pci-bridge1), independent of WiFi/BT
#     (apcie-port 0 / pci-bridge0), with its own DART (dart-apcie1) and its
#     own MSI vector range.
#   - Its power-enable line is SMC GPIO pin 0x16 (22 decimal), i.e. SMC key
#     "gP16" -- decoded directly from the ADT's packed `function-sd_pwr_en`
#     argument, and cross-checked against Asahi Linux's independently
#     RE'd `pwren-gpios = <&smc_gpio 22 GPIO_ACTIVE_HIGH>` on this exact
#     platform's PCIe port01 override.
#
# Usage:
#   python3 verify-sdreader-adt.py [path/to/adt.bin]
#
# Set AURORA_M1N1_PROXYCLIENT when m1n1 is not adjacent to this repository.
#
# IMPORTANT: m1n1's ADTNode.walk_tree() silently yields only part of the
# tree (see the source-level contract "Mu device trees are fragile" / m1n1 ADT
# notes). This script hand-rolls recursion over `._children` instead.

import argparse
import os
from pathlib import Path
import struct
import sys

EXPECTED_SMC_KEY = "gP16"
EXPECTED_SMC_PIN = 0x16

# m1n1 src/pcie.c `regs_t602x`: the first 8 `reg` entries of /arm-io/apcie are
# controller-shared, the remainder are split evenly across `#ports` ports.
# Port N's register block therefore starts at reg[SHARED_REG_COUNT + N*stride],
# which is what makes the port-1 addresses below mechanically derivable rather
# than guessed.
T602X_SHARED_REG_COUNT = 8
APCIE_PORT_LINKSTS = 0x208       # m1n1 src/pcie.c:412
APCIE_T602X_PORT_RESET = 0x82C   # m1n1 src/pcie.c:426 (PERST# for t602x)
PCIE_T602X_PORT_RID2SID_OFFSET = 0x3000  # m1n1 src/pcie.h:28

# Hardware-measured on 2026-07-29 (operator, live m1n1 session): both ports'
# LINKSTS read 0xab000208 permanently -- UP (BIT(0)) and BUSY (BIT(2)) clear.
# Pinning the addresses here means a future ADT recapture that moves the
# register windows invalidates the measurement instead of silently outliving it.
MEASURED_PORT0_BASE = 0x594008000
MEASURED_PORT1_BASE = 0x595008000
EXPECTED_DART_APCIE1_BASE = 0x595000000


class CheckFailure(Exception):
    pass


def find_path(root, parts):
    node = root
    for part in parts:
        for child in node._children:
            if child.name == part:
                node = child
                break
        else:
            raise CheckFailure(f"ADT path /{'/'.join(parts)} not found "
                                f"(missing child {part!r})")
    return node


def find_by_phandle(root, phandle):
    stack = [root]
    while stack:
        node = stack.pop()
        if node._properties.get("AAPL,phandle") == phandle:
            return node
        stack.extend(node._children)
    raise CheckFailure(f"no ADT node has AAPL,phandle={phandle}")


def decode_smc_key(packed_u32):
    """Apple ADT packs SMC keys as big-endian 4-char ASCII in a u32."""
    raw = struct.pack(">I", packed_u32 & 0xFFFFFFFF)
    return raw.decode("ascii", errors="replace")


def run(adt_path):
    workspace = Path(__file__).resolve().parents[3]
    proxyclient = Path(os.environ.get(
        "AURORA_M1N1_PROXYCLIENT", workspace / "m1n1" / "proxyclient"
    )).expanduser()
    sys.path.insert(0, str(proxyclient))
    from m1n1.adt import load_adt  # noqa: E402  (path must be set first)

    with open(adt_path, "rb") as f:
        data = f.read()
    adt = load_adt(data)

    checks = []

    def check(name, cond, detail=""):
        checks.append((name, bool(cond), detail))
        if not cond:
            raise CheckFailure(f"{name}: FAILED {detail}")

    # --- Topology: apcie root complex and both bridges exist ---
    apcie = find_path(adt, ["arm-io", "apcie"])
    check("apcie.compatible contains 'apcie,t6020'",
          "apcie,t6020" in list(apcie._properties.get("compatible") or []),
          str(apcie._properties.get("compatible")))

    bridge0 = find_path(adt, ["arm-io", "apcie", "pci-bridge0"])
    bridge1 = find_path(adt, ["arm-io", "apcie", "pci-bridge1"])
    check("pci-bridge0.apcie-port == 0",
          bridge0._properties.get("apcie-port") == 0)
    check("pci-bridge1.apcie-port == 1",
          bridge1._properties.get("apcie-port") == 1)

    bt = find_path(adt, ["arm-io", "apcie", "pci-bridge0", "bluetooth-pcie"])
    check("bluetooth-pcie sits on pci-bridge0 (independent of SD reader port)",
          bt is not None)

    # --- The SD reader node itself ---
    sdreader = find_path(adt, ["arm-io", "apcie", "pci-bridge1", "pcie-sdreader"])
    check("pcie-sdreader.device_type == 'pcie-device'",
          sdreader._properties.get("device_type") == "pcie-device")

    gl9755_props = [k for k in sdreader._properties if k.startswith("gl9755-")]
    check("pcie-sdreader carries >= 8 gl9755-* tunables "
          "(Genesys Logic GL9755 identification)",
          len(gl9755_props) >= 8, f"found {len(gl9755_props)}: {gl9755_props}")

    check("card-detect-polarity == 1 (inverted, matches Linux cd-inverted)",
          sdreader._properties.get("card-detect-polarity") == 1)
    check("write-protect-polarity == 1 (inverted, matches Linux wp-inverted)",
          sdreader._properties.get("write-protect-polarity") == 1)

    # --- DART independence from WiFi/BT ---
    dart_apcie0 = find_path(adt, ["arm-io", "dart-apcie0"])
    dart_apcie1 = find_path(adt, ["arm-io", "dart-apcie1"])
    check("dart-apcie1 (SD reader) has a different dart-id than dart-apcie0 "
          "(WiFi/BT) -- independent IOMMU domains",
          dart_apcie1._properties.get("dart-id") !=
          dart_apcie0._properties.get("dart-id"),
          f"apcie0={dart_apcie0._properties.get('dart-id')} "
          f"apcie1={dart_apcie1._properties.get('dart-id')}")

    iommu_parent = sdreader._properties.get("iommu-parent")
    mapper = find_by_phandle(adt, iommu_parent)
    check("pcie-sdreader.iommu-parent resolves under dart-apcie1",
          mapper._path.startswith("/device-tree/arm-io/dart-apcie1/"),
          mapper._path)

    # --- SMC power-enable GPIO decode ---
    pwr_fn = sdreader._properties.get("function-sd_pwr_en")
    check("pcie-sdreader has function-sd_pwr_en", pwr_fn is not None)
    smc_node = find_by_phandle(adt, pwr_fn.phandle)
    check("function-sd_pwr_en target is the SMC PMU node",
          smc_node._properties.get("compatible") == ["smc-pmu"] or
          list(smc_node._properties.get("compatible") or []) == ["smc-pmu"],
          str(smc_node._properties.get("compatible")))

    packed_key = pwr_fn.args[0]
    decoded_key = decode_smc_key(packed_key)
    check(f"function-sd_pwr_en SMC key decodes to {EXPECTED_SMC_KEY!r} "
          f"(SMC GPIO pin 0x{EXPECTED_SMC_PIN:02x}, matches Asahi Linux "
          f"pwren-gpios = <&smc_gpio {EXPECTED_SMC_PIN} GPIO_ACTIVE_HIGH> "
          f"on this platform's PCIe port01 override)",
          decoded_key == EXPECTED_SMC_KEY, f"decoded {decoded_key!r}")

    # --- Interrupt routing sanity (not a GIC/AIC line -- SMC-PMU domain) ---
    irq_parent = sdreader._properties.get("interrupt-parent")
    irq_node = find_by_phandle(adt, irq_parent)
    check("pcie-sdreader.interrupt-parent is the SMC PMU interrupt domain "
          "(card-detect/side-band, not the GL9755's own PCIe MSI)",
          irq_node._path == smc_node._path, irq_node._path)

    # The side-band card-detect is SMC PMU event bit 9, named 'sdconn' by the
    # ADT itself. This is what macOS uses to un-power-gate the port on media
    # insertion; it is NOT the GL9755's own SDHCI card-detect, which the chip
    # reports in its standard Present State register over PCIe.
    check("pcie-sdreader.interrupts == [9]",
          list(sdreader._properties.get("interrupts") or []) == [9],
          str(sdreader._properties.get("interrupts")))
    check("smc-pmu names event bit 9 'sdconn' (side-band SD card-detect)",
          smc_node._properties.get("event_name-bit9") == "sdconn",
          str(smc_node._properties.get("event_name-bit9")))

    # --- Which bridge is which: settle it from the bridges, not the children ---
    #
    # This is the load-bearing port-identity evidence. It does not rely on
    # reading the child node names at all: the two bridges are distinguished by
    # their own PERST# GPIO pin and unit-string, and both independently match
    # Asahi Linux's t600x-die0.dtsi (port00 reset-gpios = <&pinctrl_ap 4>,
    # port01 reset-gpios = <&pinctrl_ap 5>; port01 reg = <0x800 ...> i.e. PCI
    # device 1) -- and t600x-j314-j316.dtsi puts the SD card reader on port01.
    gpio0 = find_path(adt, ["arm-io", "gpio0"])
    gpio0_ph = gpio0._properties.get("AAPL,phandle")

    for bridge, node, pin in (("pci-bridge0", bridge0, 4),
                              ("pci-bridge1", bridge1, 5)):
        perst = node._properties.get("function-perst")
        check(f"{bridge}.function-perst targets /arm-io/gpio0",
              perst is not None and perst.phandle == gpio0_ph,
              f"phandle={getattr(perst, 'phandle', None)} vs gpio0={gpio0_ph}")
        check(f"{bridge}.function-perst is SoC GPIO pin {pin} "
              f"(matches Asahi reset-gpios = <&pinctrl_ap {pin} GPIO_ACTIVE_LOW>)",
              list(perst.args)[0] == pin, f"args={list(perst.args)}")

    check("pci-bridge1.AAPL,unit-string == '00010000' -> root port is PCI "
          "device 1 (00:01.0), matching Asahi port01 reg = <0x800 0 0 0 0>",
          bridge1._properties.get("AAPL,unit-string") == "00010000",
          str(bridge1._properties.get("AAPL,unit-string")))
    check("pci-bridge0.AAPL,unit-string == '00000000' -> root port is PCI "
          "device 0 (00:00.0), the WiFi/BT port",
          bridge0._properties.get("AAPL,unit-string") == "00000000",
          str(bridge0._properties.get("AAPL,unit-string")))

    # The WiFi/BT endpoints are on bridge0. Asserting this from the *wlan* node
    # (not just bluetooth-pcie) closes the "is SD maybe sharing port 0" question.
    wlan = find_path(adt, ["arm-io", "apcie", "pci-bridge0", "wlan"])
    check("wlan is a Broadcom endpoint on pci-bridge0, i.e. NOT on the SD "
          "reader's port",
          any(str(c).startswith("wlan-pcie,bcm")
              for c in (wlan._properties.get("compatible") or [])),
          str(wlan._properties.get("compatible")))

    # Negative: only the SD reader's port carries the extra SMC power gate.
    for bridge, node in (("pci-bridge0", bridge0),
                         ("pci-bridge0/wlan", wlan),
                         ("pci-bridge1", bridge1)):
        check(f"{bridge} has NO function-sd_pwr_en (only the pcie-sdreader "
              f"endpoint node carries the SMC rail)",
              "function-sd_pwr_en" not in node._properties)

    # --- The port is media-power-gated: the rail is OFF unless asserted ---
    check("pcie-sdreader.power-gate-with-media == 1 (macOS keeps the GL9755 "
          "rail and port 1 down until a card is inserted, so nothing in a "
          "cold Windows boot chain powers it by default)",
          sdreader._properties.get("power-gate-with-media") == 1,
          str(sdreader._properties.get("power-gate-with-media")))
    check("pci-bridge1 has 'manual-enable' (firmware, not hardware autonomy, "
          "must bring this port up)",
          "manual-enable" in bridge1._properties)
    check("pci-bridge1.t-refclk-to-perst == 100 and perst-to-config == 100 "
          "(the two 100 ms settle delays Linux's pcie-apple.c applies around "
          "pwren/PERST for this port)",
          bridge1._properties.get("t-refclk-to-perst") == 100 and
          bridge1._properties.get("perst-to-config") == 100,
          f"t-refclk-to-perst={bridge1._properties.get('t-refclk-to-perst')} "
          f"perst-to-config={bridge1._properties.get('perst-to-config')}")

    # m1n1 src/pcie.c already implements this exact override, and its comment
    # names the SD card reader as the reason "expected-link-speed" exists.
    check("pci-bridge1.maximum-link-speed == 1 but pcie-sdreader."
          "expected-link-speed == 2 (m1n1's existing child-node override path)",
          bridge1._properties.get("maximum-link-speed") == 1 and
          sdreader._properties.get("expected-link-speed") == 2,
          f"bridge={bridge1._properties.get('maximum-link-speed')} "
          f"child={sdreader._properties.get('expected-link-speed')}")

    # --- Port/DART register windows: make the measured addresses derivable ---
    regs = list(apcie._properties.get("reg") or [])
    port_count = apcie._properties.get("#ports")
    check("apcie #ports == 4", port_count == 4, str(port_count))
    port_regs = len(regs) - T602X_SHARED_REG_COUNT
    check("apcie reg[] splits evenly into per-port blocks after the 8 shared "
          "entries (m1n1 regs_t602x.shared_reg_count)",
          port_regs > 0 and port_regs % port_count == 0,
          f"{len(regs)} entries, {port_regs} port entries, {port_count} ports")
    stride = port_regs // port_count

    port0_base = regs[T602X_SHARED_REG_COUNT + 0 * stride].addr
    port1_base = regs[T602X_SHARED_REG_COUNT + 1 * stride].addr
    check(f"port 0 register block == {MEASURED_PORT0_BASE:#x} "
          f"(so LINKSTS == {MEASURED_PORT0_BASE + APCIE_PORT_LINKSTS:#x}, the "
          f"address measured down on hardware)",
          port0_base == MEASURED_PORT0_BASE, f"{port0_base:#x}")
    check(f"port 1 register block == {MEASURED_PORT1_BASE:#x} "
          f"(so the SD reader's port has LINKSTS "
          f"{MEASURED_PORT1_BASE + APCIE_PORT_LINKSTS:#x}, PERST# "
          f"{MEASURED_PORT1_BASE + APCIE_T602X_PORT_RESET:#x}, RID2SID table "
          f"{MEASURED_PORT1_BASE + PCIE_T602X_PORT_RID2SID_OFFSET:#x})",
          port1_base == MEASURED_PORT1_BASE, f"{port1_base:#x}")

    dart1_reg = list(dart_apcie1._properties.get("reg") or [])
    check(f"dart-apcie1 (the SD reader's IOMMU) is at "
          f"{EXPECTED_DART_APCIE1_BASE:#x}, so its per-SID TCR/TTBR live at "
          f"+0x1000/+0x1400 (m1n1 hw/dart8110.py)",
          len(dart1_reg) >= 1 and dart1_reg[0].addr == EXPECTED_DART_APCIE1_BASE,
          f"{dart1_reg[0].addr:#x}" if dart1_reg else "no reg")

    # --- The port-control back-reference proves the reader owns port 1 ---
    port_ctl = sdreader._properties.get("function-pcie_port_control_sd")
    check("pcie-sdreader has function-pcie_port_control_sd", port_ctl is not None)
    check("function-pcie_port_control_sd targets /arm-io/apcie",
          find_by_phandle(adt, port_ctl.phandle)._path == apcie._path,
          find_by_phandle(adt, port_ctl.phandle)._path)
    check("function-pcie_port_control_sd's argument is pci-bridge1's own "
          "phandle -- the ADT's own cross-check that the SD reader's "
          "power-gated port is port 1, not port 0",
          list(port_ctl.args)[0] == bridge1._properties.get("AAPL,phandle"),
          f"arg={list(port_ctl.args)[0]} "
          f"bridge1 phandle={bridge1._properties.get('AAPL,phandle')} "
          f"bridge0 phandle={bridge0._properties.get('AAPL,phandle')}")

    # --- The top-level helper node carries the same two functions ---
    helper = None
    for child in adt._children:
        if child.name == "pcie-sdreader-helper":
            helper = child
            break
    check("/pcie-sdreader-helper exists at the ADT root (the node macOS'"
          " helper driver binds to in order to power the rail and un-gate the "
          "port on an 'sdconn' event)", helper is not None)
    check("/pcie-sdreader-helper's function-sd_pwr_en is byte-identical to the "
          "endpoint node's (same SMC key and same mode word)",
          helper._properties.get("function-sd_pwr_en").phandle == pwr_fn.phandle
          and list(helper._properties.get("function-sd_pwr_en").args)
              == list(pwr_fn.args),
          str(helper._properties.get("function-sd_pwr_en")))
    check("/pcie-sdreader-helper is wired to the same SMC PMU 'sdconn' event 9",
          list(helper._properties.get("interrupts") or []) == [9] and
          helper._properties.get("interrupt-parent") == irq_parent)

    # --- The SMC mode word is NOT derivable from the ADT ---
    #
    # Every *other* SMC-GPIO power enable in this ADT carries mode word
    # 0x800000 (dp2hdmi_pwr_en, hdmi_pwr_en, amfm reg_on, stockholm enable) and
    # every reset line carries 0x010000 (afe-reset, stm-reset, dp2hdmi reset).
    # sd_pwr_en carries 0. m1n1's own dcp.c writes `mode | 1` (0x800001) for the
    # HDMI rails, which for this pin would degenerate to a bare 0x1 -- i.e.
    # CMD_ACTION, not CMD_OUTPUT, in Asahi's gpio-macsmc.c decode. So the
    # correct write value for gP16 cannot be read out of the ADT; it has to come
    # from the generic macsmc-gpio encoding (CMD_OUTPUT | 1 == 0x01000001) or
    # from a hardware read-back. This check pins the ADT fact so the ambiguity
    # is recorded rather than rediscovered.
    check("function-sd_pwr_en mode word is 0 (unlike every other SMC GPIO "
          "power enable in this ADT, which uses 0x800000) -- the SMC write "
          "value is therefore NOT derivable from the ADT alone",
          len(list(pwr_fn.args)) >= 2 and list(pwr_fn.args)[1] == 0,
          f"args={list(pwr_fn.args)}")

    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("adt", nargs="?", default=os.environ.get("AURORA_ADT_PATH"))
    args = parser.parse_args()
    if not args.adt:
        parser.error("ADT capture required: pass PATH or set AURORA_ADT_PATH")
    adt_path = str(Path(args.adt).expanduser())
    print(f"Verifying SD reader ADT contract against: {adt_path}")
    try:
        checks = run(adt_path)
    except CheckFailure as e:
        print(f"FAIL: {e}", file=sys.stderr)
        return 1
    except Exception as e:  # noqa: BLE001 - report and fail closed
        print(f"FAIL: unexpected error: {e}", file=sys.stderr)
        return 1

    for name, ok, detail in checks:
        status = "PASS" if ok else "FAIL"
        suffix = f" ({detail})" if detail else ""
        print(f"  [{status}] {name}{suffix}")

    print(f"\nSD READER ADT CONTRACT: PASS ({len(checks)}/{len(checks)} checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
