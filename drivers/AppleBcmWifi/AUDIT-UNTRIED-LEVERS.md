<!-- Independent audit, 2026-08-05. Written by a separate session at the
     user's request, deliberately placed here so the Wi-Fi owner sees it.
     Nothing in drivers/AppleBcmWifi/ was modified. Its purpose is to name
     levers NOT yet pulled and assumptions that measurement has falsified,
     not to re-propose what 0.33-0.38 already tried. -->

# BCM4388 Wi-Fi: what has NOT been tried — forensic audit (task #15)

Date: 2026-08-05 late / 2026-08-06 early UTC.
Scope: host-side research only. No guest access, no writes to `drivers/AppleBcmWifi/` or any live tree.

**Moving-target warning.** The Codex session
(`/Users/dj/.codex/sessions/2026/08/03/rollout-2026-08-03T23-30-52-*.jsonl`, still
being written as of 02:51Z) advanced far past the 0.36 changelog the task brief was
written against. Versions 0.37 (failed) and 0.38 (in flight at time of writing)
exist only in that session and the uncommitted working tree. Section 1 summarizes
what it has already measured **so nobody re-assigns it**; sections 2-5 are the
audit deliverable.

---

## 1. State of play — measured tonight, do not repeat

All timestamps are from the session JSONL (UTC). These are the session's own live
hardware measurements (m1n1 proxy on the J414s, guest paused or absent):

* **The TCM decode is not a BAR-sizing problem.** The BAR2 sizing mask reads the
  correct `0xff000004` (16 MiB) even in the dead state (00:13Z). In the dead state
  an EL2 guarded read of BAR2+RamBase returns **Unsupported Request** — the
  endpoint stops *claiming* the address (00:44Z). Earlier captures latched
  **Signaled Target Abort** in the function's PCI status instead
  (`AppleBcmWifiSignedBoot.h:130-163`): the same dead aperture presents as CA for
  posted writes and UR/SError for reads, at different times. Decode presence is
  device *state*, not configuration.
* **The decode opens on a sys_mem reset→up edge.** Clean-silicon result (00:17Z,
  02:25Z): taking the sys_mem wrapper (`0x18124000`) from reset to
  `IOCTL=CLK, RESET_CTL=0` immediately makes the whole flat BAR2 aperture decode,
  `+0x200000` through `+0x4dfffc` (verified read-back of `0xa5a55a5a` at physical
  `0x5c1200000` from every CPU, 01:52Z). Merely *observing* an already-up wrapper
  does not arm it — Windows inherits "up" and faults.
* **Exonerated one at a time on silicon** (00:19Z-01:52Z): the `0x4e0`
  REG_BAR2_CONFIG write-back (non-destructive, neither necessary nor sufficient),
  the ChipCommon watchdog reset (does not restore decode; on a dead endpoint it
  collapses the dynamic backplane), `TLCNTRL_5=0xffffffff`, config `0x94` write,
  BAR relocation `0xc0000000→0xc1000000`, endpoint MSI programming, D3→D0 replay,
  mailbox mask/ack, ARM halt + three D11 disables, the exact 2.27 MB posted-write
  stream with readback, CPU locality (all cores read TCM fine), and the Bluetooth
  sibling race (fn1 disabled in all control sets, still faults).
* **fn0 `0x84 = 0` is correct.** Linux runs the flat window with `0x84=0`;
  live mutation to `0x18000000` restored only the low backplane window, and fn1's
  `0x19000000` is that function's BT-RAM window, not a template (00:05-00:10Z,
  `AppleBcmWifiCore.h:49-87`). The "nothing programs fn0's 0x84 and that is the
  bug" theory is dead — correctly retired in 22:40Z and Hardware.h.
* **cfg `0x88` (vendor subsystem control) bit 16 is sampled at the sys_mem reset
  transition** — its state *at the edge* decides whether the core can leave reset;
  flipping it afterwards does nothing (00:18Z). Windows-observed value `0x80380`.
* **0.37** (attach reset moved to `EvtDeviceD0Entry`) still faulted at
  `BAR2+0x200000` on forced bind (02:10Z). **0.38** adds a forced sys_mem
  reset-cycle in D0 (`AppleBcmWifiHwResetSysMemDecoderForD0`,
  `AppleBcmWifiHardware.c:3065`, called from `HwSetPassive` at `:3194`), no BAR2
  probe, and was mid-deployment at 02:51Z. Its reset primitive
  (`AppleBcmWifiCoreDisable`/`CoreReset`, `:2764-2868`) *does* verify the
  mid-cycle assert (`RESET_CTL` must read back as RESET, `:2795-2810`), so a
  silently-dropped assert write cannot fake a successful edge. That hole is closed.
* **Host-log corroboration (AuroraDbg archive).** Every 0.33-0.37 normal boot on
  08-05 shows the *identical* signature: 7 SYNC aborts + 7 SERRORs per boot,
  ESR `0x92000010`, FAR = BAR2 base + `0x200000` (`0x5c1200000`, or
  `0x5c0200000` in the two boots where BT-disable moved BAR2 to `0xc0000000` —
  the FAR tracks the BAR base, same offset), ELR at a slowly drifting RVA
  (0x11c78→0x11c98→0x11e2c) that is the same source-level `ldr w8,[x8]` TCM
  read recompiled. Registers at the 0.36 fault: `x1=0x200000, x2=4` — a 4-byte
  read at RAM offset 0. PnP: `state=775, problem=0, completion=259
  (STATUS_PENDING)` on every one. Files:
  `~/Library/Application Support/AuroraDbg/logs/fault-guest-exception-20260805-{190653,192641,194431,195958,204123,205335,213612,220956,222721}.json`
  with matching `boot-internal-storage-*.log`. The 13 archived BAR0+0 aborts
  (08-03 20:50 → 08-04 22:03, all RVA 0x11084) plus one more at 18:11 on 08-05
  belong to the now-disabled cold BAR0 route and stopped when it was cleared.

The one clean-room proof the session queued but (per the transcript) never
actually ran: **force-cycling sys_mem while paused at the exact Windows fault**
(02:25Z "will force-cycle … to prove or refute"; 02:31Z resets and goes to code
instead). 0.38's premise — that the edge works *in the Windows-inherited state*,
not just from cold silicon — is therefore still unproven at the moment 0.38 boots.

---

## 2. The single highest-value untried lever

**Read — then drive — the PCIe2 core's clock/power-domain registers:
`CLK_CTL` (PCIe2 + 0x1e0), `PWR_CTL` (PCIe2 + 0x1e8), and config `CLK_CTL_ST`
(config 0xA8, ForceALP/ForceHT).**

Evidence this is the mechanism, and that nobody has pulled it:

1. It is the only mechanism consistent with *every* measurement. "Wrapper reads
   up, decode dead" is the classic signature of a **gated power/clock domain**:
   the AI wrapper registers live in the always-on backplane domain and keep
   answering, while the SRAM array and the PCIe2 core's BAR2 claim logic sit in a
   gated domain. A gated target explains reads-return-stale/UR, posted writes
   silently dropped with STA latched, cold-only reproduction (warm boots inherit
   powered domains), and why a genuine reset→up **edge** — which requests the
   core's clock/power via `FGC|CLK` — revives decode while a state *check* does
   not.
2. Apple's own driver manages these registers. m1n1's tracer regmap — written by
   watching macOS on this silicon family — names the fields:
   `REG_PWR_CTL: PWRON_DMN0-4, ST_DMN0-4, BT_STATUS` and `REG_CLK_CTL: FORCEALP,
   FORCEHT, HAVEHT, BP_ON_HT…` at PCIe2 `0x1e0/0x1e8`
   (`m1n1/proxyclient/hv/trace_wlan.py:244-276, 408-409`), and `CLK_CTL_ST` at
   config `0xa8` (`:37`). Broadcom's own dhd host driver forces HT clock before
   backplane access. brcmfmac never touches any of them (verified: zero hits in
   `reference-brcmfmac-asahi/.../pcie.c`, `chip.c`).
3. Nobody here has ever read them. `PWR_CTL`: **0 mentions** in the entire 195 MB
   Codex session. `0x1e8`: 7 incidental hits (regmap listings). The driver:
   zero references (`rg PWR_CTL|0x1e8|PwrCtl drivers/AppleBcmWifi` → nothing).
   No telemetry field carries them. Every dead-state capture tonight recorded
   config space, wrappers, MSI, DART — never the one register bank that reports
   whether the domain behind the aperture is actually powered.

**The test (cheap, safe, decisive).** Reads go through the *proven-safe* fixed
PCIe2 alias (BAR0 + 0x2000; validated all night). Capture `0x1e0`/`0x1e8` and
config `0xa8`:
  (a) in the Windows dead state (any paused fault — `abg m1n1 eval` reads),
  (b) in the m1n1 clean live state,
  (c) before/after the forced sys_mem edge.
* **Confirms:** `ST_DMN*` (or `HAVEHT/BP_ON_HT`) differ between (a) and (b) —
  mechanism found; the fix is then a driver write (`PWRON_DMN*` request, or
  config `0xA8` ForceHT held through download) rather than ever-deeper reset
  choreography.
* **Kills:** identical values in dead and live states — the domain theory dies
  and section 4 P2/P7 take over.
* Offline share: the telemetry fields and decode support can be written now;
  the reads themselves need one paused capture (no reboot even required —
  attachable to the next natural 0.38/0.39 fault).

---

## 3. Load-bearing assumptions I assess as FALSE

**(a) "An MSI can be delivered on this platform today" — the premise of 0.33's
redesign ("connect MSI before releasing CA7 … accept message-signaled
delivery").** Measured: `InterruptCount=0` in every telemetry record ever taken,
for *both* functions of the die; the Bluetooth transport works only because a
poll timer drains its ring (auto-memory: `HciPollIntervalMs` must never be 0);
the AIC HAL itself declares MSI "not the preferred path … it is the only path"
(`drivers/AppleAic/aic2_platform.h:63-74`, bank [1672,1704), doorbell
`0xfffff000`, data 0). The chain's *configuration* now measures healthy — the
21:41 08-05 capture
(`build/debug-snapshots/20260805-214135-msi-diagnosis.json`) shows endpoint MSI
enabled (`ctrl 0x8B`, addr `0xfffff000`, data 0), **port0 decoder enabled**
(`config 0x101`, doorbell `0xfffff000`, all 32 MSIMAP entries `0x8000000v`),
HAL bank active with line 1672 enabled — **and yet `gNtasiMsiEventCount = 0`,
and port0 carries a latched `msi_bad_data = true` that port1 does not.** That
latch is the only direct trace, ever, of an MSI write arriving at this port —
and it was *rejected on data mismatch*, on some earlier boot whose endpoint
data value nobody recorded. So: no MSI has ever completed the trip, the one
observed arrival died in the port's data-match stage, and the historical
`InterruptCount=0` era may additionally involve the **legacy dormant handoff**,
which ends with `disable_port0_msi` and pins `msi_config_after == 0`
(`m1n1/src/bcm4388_handoff.c:889, 748, :650`) — the opposite end-state of the
current v2 handoff (`m1n1/src/wireless_handoff.c:689` →
`pcie_t602x_bcm4388_setup_port0`, `m1n1/src/pcie.c:387`). Nothing Windows-side
can repair the port either way: the ApplePcie driver is a stub whose
`PrepareHardware` returns `STATUS_NOT_IMPLEMENTED`
(`drivers/ApplePcie/README.md`). Until one delivered interrupt is *observed*,
every design that waits on MSI is betting against all existing evidence. The
wifi driver's poll timer (with `PollIntervalMs=0` refused,
`AppleBcmWifi.c:1306-1323`) must stay the primary drain, and firmware-boot
detection must poll `MAILBOXINT`/shared-RAM rather than "accept" inferred MSIs.

**(b) "The `REG_BAR2_CONFIG` (0x4E0) write-back sizes the TCM aperture on
BCM4388" — still asserted as "mandatory" in the inx changelog and
`AppleBcmWifiHardware.c:3741-3800`.** Falsified three independent ways: 0.34/0.35
live telemetry (read/wrote `0x19`, no sizing side effect, both bus paths); clean
silicon 01:02Z (non-destructive *and* not needed — TCM opens on the sys_mem edge
without it); and the task brief's own framing. Upstream's comment ("BAR1 window
may not be sized properly") described some part in Broadcom's past; on this part
the write-back is cargo. Harmless to keep, wrong to reason from.

**(c) "The measured 2 MB decode `[0, 0x1fffff]` is an aperture-sizing fact."**
The same aperture was also measured *entirely* dead including offset 0
(`AppleBcmWifiHardware.h:370-376`), and dead-state probes return UR (nobody
claims), not a boundary CA. The "2 MB" was a snapshot of one state, not a
property. The driver's own header already warns "do not infer aperture depth
from an abort address" — that warning deserves promotion to the changelog.

**(d) "The Start=3 control boot removed the driver from the equation."** Start=3
is SERVICE_DEMAND_START; a PnP function driver still loads on enumeration —
and the abort's ELR resolves *inside AppleBcmWifi.sys* (RVA 0x11084). The
control validly exonerated the sizing quirk; it says nothing about the driver's
first MMIO read being the trigger. (The 22:17Z session capture confirmed: the
load-time abort is `AppleBcmWifiBackplaneRead32(0x00200000)` through BAR0's
dynamic window on a cold chip — the driver's own read, in a state where that
route is structurally unsafe. The cold BAR0 route is now disabled; the 13-abort
family should not recur.)

---

## 4. Ranked proposals

Each: what to do, the observation that confirms/kills it, and whether it can be
done offline.

**P1 — Power/clock domain interrogation (section 2).** Add
`clk_ctl`/`pwr_ctl`/`cfg_a8` pre/post fields to start telemetry; read at
D0-attach, after the sys_mem edge, and at fault time. Confirm: dead-vs-live
delta in `ST_DMN*`/`HAVEHT`. Kill: identical. Then, as the *fix*, hold config
`0xA8` ForceHT (or `PWR_CTL` PWRON request) through download and release.
Offline: code+tests now; needs one paused capture to read.

**P2 — If 0.38 fails: collapse the gap between the edge and the first TCM
access to zero.** 0.38 runs the sys_mem edge in `EvtDeviceD0Entry`; pci.sys then
programs the MSI capability and the framework connects the interrupt *before*
`D0EntryPostInterruptsEnabled` does the download. Every op in that gap was
exonerated in isolation, but never in sequence-context. Move (or repeat) the
edge into `D0EntryPostInterruptsEnabled`, immediately before the copy, with no
intervening config-space traffic. Confirm: fault moves/disappears. Kill: same
fault with a zero-gap edge — then the killer is not endpoint-visible traffic,
and P1/P7 are the only candidates left. Offline: pure code motion.

**P3 — Reinstate the zero-read decode oracle before the copy.** The project
already proved a safe probe: two posted writes into TCM, then read PCI STATUS
via config for the STA latch — "detected WITHOUT reading TCM"
(`AppleBcmWifiSignedBoot.h:156-163`). 0.38 deleted every BAR2 probe because a
*read* proof is an SError. Reinstate the write+status form with two fixes:
**clear the stale STA latch first** — status still reads `0x810` (STA bit 11
set) even in the healthy 21:41 capture, an uncleared RW1C scar that would
false-positive the oracle — and check the port/RC error status too, because
the dead state has also presented as UR (nobody claims), which latches nothing
on the endpoint. Confirm/kill is per-boot: a failed oracle yields Code 10 +
telemetry instead of a machine-down hypervisor fault. This is the meta-lever —
it converts every future TCM experiment from "one fault per data point" to
"one boot per data point". Offline: entirely.

**P4 — Ground truth: one macOS session under the m1n1 hypervisor with
`trace_wlan.py`.** Verified tonight by exhaustive search (agent report): **no
m1n1 trace of macOS touching this chip exists anywhere on this host** — every
"what Apple does" claim in the tree is transitively inherited from brcmfmac.
The tracer is sitting ready
(`m1n1/proxyclient/hv/trace_wlan.py`, 4388 backplane table included); it needs
only: `devno` fix for T6020, the right DART path, and adding names for
`0x1e0/0x1e8/0x228/0x4e0` (full 4 KB config space is traced regardless). One
session answers: does macOS drive `PWR_CTL`/`CLK_CTL` (P1), does it cycle
sys_mem per boot, does it ever touch `0x84`/`0x4e0` on fn0, and what MSI
address/data it programs. Not offline (needs the machine booted into macOS once)
— schedule it the next time the hardware is free; it is the single cheapest
source of decisive data per hour spent.

**P5 — Make "MSI never delivers" a solved question instead of a memory note.**
The instrumentation already exists — the `msi-diagnosis` collector reads
endpoint caps, port0/1 decoders, MSIMAP, HAL globals and kernel gates
(`build/debug-snapshots/*-msi-diagnosis.json`, 8 samples). What's missing is
the *experiment around the one anomaly it found*: port0's latched
`msi_bad_data = true`. Do this: (i) record `PORT_INTSTAT`, then W1C-clear the
`msi_bad_data`/`msi_err` bits; (ii) run one BT-**enabled** boot (BT firmware
demonstrably completes rings, so it must attempt MSIs) and re-run the
collector: `msi_bad_data` re-latching with `gNtasiMsiEventCount` still 0
pinpoints the break to the port's data-match against the endpoint's programmed
data value — compare the BT function's live MSI data against MSIMAP; an event
count > 0 means delivery works and the wifi problem is only that its firmware
never booted; (iii) also read the WLAN DART SID1 fault registers — a latched
fault near `0xfffff000` means MSI writes are dying in *translation* before the
port. Confirm: first observed `gNtasiMsiEventCount` increment. Kill: clean
port, clean DART, still zero events with live BT traffic — then the AIC
[1672,1704) bank routing is the suspect. Host-side except the reads
(paused-session `abg m1n1 eval`, no new boot images needed).

**P6 — Escape hatch if the Windows-context kill survives P1-P3: preload from
m1n1.** The clean m1n1 context provably opens TCM, and 22:10Z showed a previous
boot's live firmware (valid shared-info pointer `0x0043d800` at RAM top) that a
warm Windows start could attach to. Downloading firmware and releasing CA7 from
m1n1 before Mu — making Windows always the "warm attach" case — sidesteps the
cold decode problem entirely, at the cost of moving firmware policy into the
boot chain. Precedent: the fn1/Bluetooth asymmetry (fn1's Windows-context
download works; fn0's dies) says the kill tracks the *sys_mem target*, not
Windows PCI plumbing — so this should genuinely work. Heavy; propose only after
P1/P2 fail.

**P7 — Instrument the kill instead of guessing it.** Snapshot the full 256-byte
config header plus `0x4c/0x58-0x64/0xa8/0xb4/0xbc` into telemetry at three
points: end of PrepareHardware, entry of D0, fault time. The session replayed
every *suspected* op clean in isolation; a byte-level diff of what actually
changed between "worked in m1n1" and "dead under Windows" removes the need to
suspect. Offline: code now, data on next fault.

---

## 5. Searched, found nothing — negative results to save the next person

* **macOS/iBoot trace corpus: does not exist.** Exhaustive search of
  `AuroraSilicon` (repo + parent), all m1n1 checkouts (4 local + 8 under
  `Asahi/`), `apple_silicon_nt_drivers`, `~/Library/Application
  Support/AuroraDbg` (513 logs), shell histories. `trace_wlan.py` is pure
  upstream (3 marcan commits), never run here. The predecessor repo's
  purpose-built probe (`apple_silicon_nt_drivers/tools/probe-j414s-wifi-tcm-aperture.py`)
  and OTP capture tool have **no saved output** anywhere.
* **Resizable BAR: dead end, definitively.** "resizable"/RBAR: 0 hits in the
  195 MB session; `0x228` appears only inside brcmfmac's post-watchdog
  config-restore list, which is gated to PCIe2 core rev ≤ 13 (this part is
  rev 74 — `trace_wlan.py:464`) and so never runs; the BAR sizing mask measured
  correct in the dead state; and Mu's PciBus enumeration (serial-console.log,
  `PciBus: Discovered PCI @ [01|00|00]`) shows **no RBAR capability advertised
  at all** — BAR1 (resource 2) is fixed `Mem64, Length 0x1000000` at config
  offset 0x18.
* **No decoded Wi-Fi start telemetry exists host-side.** `start_generation`,
  `tcm_gate`, `probe_stage`, `firmware_status`, `InterruptCount`: 0 hits across
  all of `~/Library/Application Support/AuroraDbg/logs/` (4× events.jsonl,
  122 MB serial-console.log, ~440 boot logs, ~60 fault JSONs) and all 308
  debug-snapshot JSONs. The record lives only in the guest registry
  (`AppleBcmWifiStartTelemetryV1`); the shipped free build emits zero
  `AppleBcmWifi` serial lines. The fault collectors gather 12 diagnostics but
  **no PCI config-space dump** — adding one (endpoint header + Broadcom vendor
  regs 0x70-0xA8 + PM/MSI/PCIe caps) to the fault path would have answered half
  of this week's questions for free.
* **BAR1/TCM window *sliding* (config 0x84, dhd-style): not needed.** brcmfmac
  has no such code (no `0x84` hits in the Asahi reference), runs 4388 flat with
  `0x84=0`, and the live mutations tonight showed sliding does not expose SRAM.
  fn1's `0x84=0x19000000` is a Bluetooth-specific window, not a missing fn0
  ingredient.
* **brcmfmac contains no clock/power management for PCIe** — no `CLK_CTL_ST`,
  no `PWR_CTL`, no ForceHT (checked `pcie.c`, `chip.c`). If P1 turns out to be
  the mechanism, the fix has no upstream template; the nearest references are
  Broadcom dhd (ForceHT before backplane access) and whatever macOS does (P4).
* **The Codex session has already burned:** every hypothesis in section 1's
  exonerated list, plus deployment-lane traps worth knowing — PnP repeatedly
  kept a *deleted* `oem*.inf` binding so three "test boots" (0.34 first boot,
  0.36 first boot, 0.37 first boot) actually exercised stale binaries; any
  future boot result is only valid after confirming the loaded image's hash
  against DriverStore.
* **m1n1 `bcm4388_handoff.c` / `wireless_handoff.c` / `pcie.c`:** fully read;
  the DART deny-all + doorbell-page mapping and RID2SID routing are coherent and
  not implicated in the outbound (BAR2) failure — DART is inbound-only. Their
  MSI end-state divergence is section 3(a).
* **AIC HAL MSI table:** `aic2_platform.h` already models T6020 MSI correctly
  (bank 1672-1704, `0xfffff000`, data 0) and documents INTx as masked-by-m1n1 —
  MSI really is the only interrupt path; there is no INTx fallback to try.

---

# Addendum — the wireless corpus that exists is a FIRMWARE corpus, not a tracer corpus

Added 2026-08-05 after a full content sweep of `build/`. This corrects a
likely misreading, and it is the last place that had not been grepped.

## The trap

`build/j414s-wireless-superset-recon-v1/` (2026-08-03) looks like what you
want. It self-describes as:

    "machine": { "target": "J414s", "compatible": "apple,j414s",
                 "board_type": "apple,tokara" },
    "pci": { "wifi": "14e4:4434", "bluetooth": "14e4:5f72",
             "chip": "BCM4388" },
    "source_store": "/usr/share/firmware"

macOS provenance, a `14e4:4434` match, a J414s target. It is easy to land here
searching for "the J414s wireless corpus" and conclude the tracer data exists.

**It is a hash-pinned harvest of Apple's Broadcom firmware bundle** — two chip
revisions (`C-4388__s-B0`, `C-4388__s-C0`), each with `.trx` (~2.5 MB),
`.clmb`, `.txcb`, `.pcfb`, `.ptb`, `.man`, `.sig`, 15 NVRAM variants
(`P-tokara{,-ID,-X0,-X2,-X3}_M-WLMT_V-u__m-4.{3,5,7}.txt`) and
`tokara-PlatformConfig.plist`. The NVRAM is ordinary Broadcom SROM/board
config: `sromrev=11`, `boardrev=0x1100`, `boardtype=0x09c5`,
`boardflags=0x10401001`, `vendid=0x14e4`.

Grepped for `0x80|0x84|0x228|0x4e0|BAR|window|config.?write|TCM`:
**zero matches** in `superset.json`. The plist has no `pcie|bar|window` hits.

It tells you **which firmware and NVRAM to feed the part**. It says nothing
about **how macOS drives config space to get it there**.

## What this means

**No m1n1 hypervisor tracer corpus capturing macOS or iBoot driving the
BCM4388 exists anywhere on this machine.** Config offsets 0x80, 0x84, 0x228
and 0x4E0 have never been observed being written by Apple's stack, and the TCM
window has never been watched during a firmware download.

The three categories of wireless evidence that DO exist are Apple firmware
assets (the superset above), Windows-side driver telemetry and guest-exception
archives, and static PCI identity snapshots. None of them observe Apple's own
programming sequence. **Every claim about how this part must be brought up is
therefore inherited from brcmfmac, not measured from Apple.**

## Why this strengthens the tracer proposal rather than weakening it

You already hold the exact firmware images and NVRAM this part needs. A single
`trace_wlan.py` run under the m1n1 hypervisor would capture macOS loading
*these specific artifacts* — converting the aperture, window and power-domain
questions from inference into observation in one session.
