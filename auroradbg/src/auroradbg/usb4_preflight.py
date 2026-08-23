# Copyright (c) 2026 Aurora Silicon

"""Read-only ACIO pre-power sample, executed inside the m1n1 proxyclient.

Strictly non-mutating: no writes, no power-state change, no PHY arming, no
mux write, and no clock gate is enabled -- not even i2c0.

It is two-phase and self-gating on purpose. Phase 1 reads only always-on
PMGR registers. Phase 2 reaches ACIO MMIO ONLY for an instance whose every
real clock gate already reads ACTUAL=ACTIVE, because reading ACIO MMIO while
the complex is gated can SError or hang the target. When an ACIO is gated the
probe says so and reads nothing -- that refusal is itself the datum.

The headline value is rc_base + 0xa8 masked with 0x7f000000: if it already
equals 0x01000000 with the gates ACTIVE, iBoot left the complex up and
configured, and the bring-up should ADOPT it rather than PWRGATE and re-raise
it underneath a running coprocessor.
"""

PREFLIGHT_SOURCE = r'''
import traceback

print("========== ACIO PRE-POWER PROBE (READ-ONLY) ==========")
print("No writes. No power-state changes. No PHY arming. No mux writes.")
print("No clock gate is enabled by this script.")

r32 = u.proxy.read32

# ---------------------------------------------------------------- PMGR (always on)
try:
    u.adt.pmgr_init()
except Exception as e:
    print("pmgr_init: %r" % (e,))

pm = u.adt["/arm-io/pmgr"]
devs = list(pm.devices)
by_id = {}
for d in devs:
    try:
        by_id[u.adt.pmgr_dev_get_id(d)] = d
    except Exception:
        pass

def ps_addr(dev):
    ps = pm.ps_regs[dev.psreg]
    base = pm.get_reg(ps.reg)[0]
    return base + ps.offset + dev.psidx * 8

PS = {0: "PWRGATE", 4: "CLKGATE/auto", 15: "ACTIVE"}

print("")
print("--- PMGR CIO reconfiguration register (RegMap 0 + 0xa02c) ---")
# Safe: PMGR RegMap 0 is always accessible and 0x80000 bytes long, so 0xa02c
# is well inside it. Read only -- this is the register the T6020 reconfig
# pulse targets; done bits live at 1 << (16 + slot).
try:
    pmgr0 = pm.get_reg(0)[0]
    v = r32(pmgr0 + 0xa02c)
    print("  pmgr_regmap0      = %#x (size %#x)" % (pmgr0, pm.get_reg(0)[1]))
    print("  [0xa02c]          = %#010x" % v)
    print("  request bits[3:0] = %s" % format(v & 0xf, "04b"))
    print("  done bits[19:16]  = %s   (slot n done == bit 16+n CLEAR)"
          % format((v >> 16) & 0xf, "04b"))
except Exception as e:
    print("  FAILED %r" % (e,))

# ---------------------------------------------------------------- per-ACIO
for idx in (0, 1, 2):
    print("")
    print("=== acio%d ===" % idx)
    try:
        node = u.adt["/arm-io/acio%d" % idx]
    except Exception as e:
        print("  ADT ABSENT: %r" % (e,))
        continue

    try:
        gates = list(node.clock_gates)
    except Exception as e:
        print("  clock-gates FAILED: %r" % (e,))
        continue
    print("  clock-gates = %r" % (gates,))

    all_active = True
    seen_any = False
    for gi, gid in enumerate(gates):
        dev_id = gid & 0xffff
        d = by_id.get(dev_id)
        if d is None:
            print("  gate[%d] id=%-5d  <no PMGR device record>" % (gi, dev_id))
            all_active = False
            continue
        virtual = bool(d.flags.no_ps)
        if virtual:
            print("  gate[%d] id=%-5d %-18s VIRTUAL (no PS register, not read)"
                  % (gi, dev_id, d.name))
            continue
        try:
            a = ps_addr(d)
            reg = r32(a)
            tgt = reg & 0xf
            act = (reg >> 4) & 0xf
            seen_any = True
            if act != 15:
                all_active = False
            print("  gate[%d] id=%-5d %-18s @%#x = %#010x  TARGET=%s ACTUAL=%s"
                  % (gi, dev_id, d.name, a, reg,
                     PS.get(tgt, tgt), PS.get(act, act)))
        except Exception as e:
            all_active = False
            print("  gate[%d] id=%-5d %-18s PS read FAILED: %r"
                  % (gi, dev_id, d.name, e))

    # nub / RTKit ADT state (pure ADT, no MMIO)
    try:
        nub = u.adt["/arm-io/acio-cpu%d/iop-acio%d-nub" % (idx, idx)]
        print("  nub: pre-loaded=%r running=%r"
              % (nub._properties.get("pre-loaded"), nub._properties.get("running")))
    except Exception as e:
        print("  nub ADT FAILED: %r" % (e,))

    if not (seen_any and all_active):
        print("  >>> SKIPPING ALL ACIO MMIO READS: not every real clock gate reads")
        print("  >>> ACTUAL=ACTIVE. Reading acio MMIO while the complex is gated")
        print("  >>> can SError or hang the target, so it is not attempted.")
        continue

    # ---- gated MMIO reads: only reached when every real gate is ACTIVE ----
    try:
        nhi_base = node.get_reg(0)[0]
        rc_base = node.get_reg(2)[0]
        print("  nhi_base=%#x rc_base=%#x" % (nhi_base, rc_base))

        fw = r32(rc_base + 0xa8)
        masked = fw & 0x7f000000
        print("  rc+0xa8 FW_STATE  = %#010x" % fw)
        print("  masked & 0x7f000000 = %#010x  READY(0x01000000)? %s"
              % (masked, "YES" if masked == 0x01000000 else "NO"))
        print("  rc+0x0c FW_CONTROL= %#010x" % r32(rc_base + 0x0c))

        pc = r32(nhi_base + 0x00)
        print("  nhi+0x00 pathcount= %#010x  (&0x7ff = %d, expect 12)"
              % (pc, pc & 0x7ff))
        print("  nhi+0xd0010 irqen = %#010x" % r32(nhi_base + 0xd0010))

        for hop in (0, 1):
            tx = nhi_base + 0x10000 + 0x4000 * hop
            rx = nhi_base + 0x80000 + 0x4000 * hop
            print("  hop%d TX +0x10=%#010x +0x0c=%#010x +0x14=%#010x +0x1c=%#010x"
                  % (hop, r32(tx + 0x10), r32(tx + 0x0c), r32(tx + 0x14),
                     r32(tx + 0x1c)))
            print("  hop%d RX +0x10=%#010x +0x0c=%#010x +0x14=%#010x +0x18=%#010x"
                  % (hop, r32(rx + 0x10), r32(rx + 0x0c), r32(rx + 0x14),
                     r32(rx + 0x18)))
    except Exception as e:
        print("  MMIO read FAILED: %r" % (e,))
        traceback.print_exc()

print("")
print("========== END ==========")

'''
