<!-- SPDX-License-Identifier: MIT -->
# Caps probe — hardware measurement request

**What this answers:** whether dxgkrnl on Windows 11 ARM64 (10.0.26200) accepts
a **WDDM 2.0 GpuMmu** adapter whose page-table geometry implies a **16 KiB
page**, and whether it then engages the GpuMmu path.

That is `CONTRACT.md §11` items 1–2 and `README.md §3.0` — **the largest open
architectural risk in this driver**, and the one that gates task #11's entire
userspace GPU-VA model. If the answer is no, the WDDM 2.0 decision reopens and
the fallback is the WDDM 1.3 aperture/patch model the UTM prior art shipped.

**Why it is worth running now:** it needs no working GPU.

- No MMIO is mapped, no firmware is booted, no initdata is exchanged. So it is
  **unaffected by the broken `P_GPU_INITDATA_FILL` boot chain** and does not
  wait on it.
- No interrupt is connected and no DPC is queued, so it **cannot contribute
  load to the `CLOCK_WATCHDOG_TIMEOUT` investigation**. The driver is inert by
  construction, and `tests/AgxwStartModeTests.c` asserts that as a property
  rather than a comment.
- It does not involve `AppleAgxGpu` at all, so it cannot disturb the existing
  GPU driver.

---

## 1. What still has to be built before this can run

Being explicit rather than implying it is ready:

1. **A packaging script**, `tools/internal/driver/build-apple-agx-wddm-package.sh`,
   following `build-apple-agx-gpu-package.sh` exactly: `build-macos.sh`, then
   `osslsigncode` embed-sign on the host, then MakeCat + SignTool in the WinPE
   QEMU VM using the WDK `OEM_Test_Cert_2017` lab certificate. The CDF is
   written (`AppleAgxWddm.cdf`) and the INF is written.
2. **A PnP node to bind to** — see §2, which is a genuine open question and the
   one place I would like your judgement before I commit to a shape.

Everything else — driver, INF, CDF, gates — is in the tree and building.

---

## 2. Which PnP node — the one thing I want decided before building the package

The INF currently binds `ACPI\NTAS0024`, deliberately distinct from
`AppleAgxGpu`'s `ACPI\NTAS0023` so the two front ends can never race for the
same hardware (`README.md §5`). **For the caps probe that dependency buys
nothing**, because the probe never touches the GPU — but it does mean the SSDT
must publish a second node.

**Option A — root-enumerated (`Root\AppleAgxWddm`).** No SSDT change, no ACPI
node, no GPU involvement whatsoever. Installed with `pnputil` /
`devcon install`. This is the cheapest and safest possible probe.
**Risk: I do not know that dxgkrnl accepts a root-enumerated full display
miniport.** Indirect display drivers (IddCx) are root-enumerated routinely, but
that is a different driver model. I could not establish this from the WDK
headers, and the UTM prior art is PCI-bound so it does not answer it either.

**Option B — the `ACPI\NTAS0024` node**, published by the SSDT alongside the
existing GPU node. Certainly works as a PnP binding, but requires a boot-chain
change and puts a second node next to the GPU.

**My recommendation: try A first.** If dxgkrnl refuses to start a
root-enumerated display adapter, that failure is *itself* diagnostic and costs
one boot, after which B is a known-good fallback. If you would rather not spend
a boot on an uncertainty, say so and I will build for B directly.

---

## 3. Install and enable

```console
:: 1. Install the package (test signing already enabled on this target).
pnputil /add-driver AppleAgxWddm.inf /install

:: 2. Confirm the device exists and note its instance path.
pnputil /enum-devices /class Display

:: 3. Turn ON caps-probe mode. It ships DISABLED and must stay that way in the
::    package -- tests/check-inf-umd-registration.py fails the build if the INF
::    default ever changes. This is a per-boot, by-hand action.
::    <INSTANCE> is the device's driver key under
::    HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\NNNN
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\<NNNN>" ^
    /v AgxwStartMode /t REG_DWORD /d 1 /f

:: 4. Restart the device so StartDevice re-runs, or reboot.
pnputil /restart-device "<INSTANCE>"
```

If the device does not appear at all in step 2, stop and send me the
`setupapi.dev.log` tail — that is an INF/binding failure, not a caps failure,
and the two must not be confused.

---

## 4. What to read back

**The one value that matters:**

```console
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\<NNNN>" /v AgxwCapsProbeResult
```

It is a `REG_BINARY` of `struct agxw_probe_result` (`core/agxw_startmode.h`),
little-endian, 64 bytes, written after **every** `QueryAdapterInfo` call — so a
record exists even if the adapter never finishes starting, which is exactly the
case where it is most valuable.

Please also send:

```console
:: Did the adapter start, and if not, why?
pnputil /enum-devices /class Display /problem
:: dxgkrnl's own view.
wevtutil qe System /q:"*[System[Provider[@Name='Display']]]" /c:40 /rd:true /f:text
```

**Send me the raw hex of `AgxwCapsProbeResult` — do not interpret it.** I will
decode it; the field meanings are pinned in the header and I would rather read
the bytes than a summary.

### What the fields mean, so the output is legible to you too

Offsets in bytes, all `uint32` little-endian:

| Off | Field | Reading |
| --- | --- | --- |
| 0 | `magic` | must be `41 47 58 50` (`'AGXP'`) |
| 16 | `qai_types_requested` | **the headline.** Bit 1 = DRIVERCAPS, bit 3 = GPUMMUCAPS, bit 4 = PAGETABLELEVELDESC |
| 20 | `pagetable_levels_requested` | expect `0x7` — levels 0, 1, 2 |
| 24 | `undersized_output_buffers` | non-zero ⇒ our pinned WDK disagrees with the running OS |
| 32 | `start_completed` | 1 ⇒ StartDevice returned success |

**The verdict, in one line:** if bits 1, 3 **and** 4 are all set in
`qai_types_requested`, dxgkrnl engaged the GpuMmu path and accepted the
geometry — WDDM 2.0 stands. If bit 1 is set but 3 and 4 are not, VidMm declined
GpuMmu, and that is the falsifier.

`agxw_probe_gpummu_engaged()` encodes exactly that rule, so the analysis cannot
drift from the data.

---

## 5. Possible outcomes and what each means

| Outcome | Reading | Consequence |
| --- | --- | --- |
| bits 1+3+4 set, `start_completed = 1` | GpuMmu engaged, geometry accepted | **WDDM 2.0 confirmed.** Proceed to the hardware lift and the paging DDIs. |
| bit 1 set, 3+4 clear | VidMm declined GpuMmu | **Falsifier for `CONTRACT.md §11` item 1.** Reopens WDDM 1.3 vs 2.0; I would report to you before task #11 builds further on VA ownership. |
| `pagetable_levels_requested` ≠ `0x7` | VidMm wants a different level count | Our 3-level/39-bit description is not what it expects; recoverable by re-describing, but I need the actual value. |
| `undersized_output_buffers` ≠ 0 | WDK/OS struct mismatch | Pinned WDK 26100.6584 vs running 26200. Fixable; worth knowing early. |
| device present, `start_completed = 0`, no record | StartDevice failed before any query | Most likely the root-enumeration question in §2. Send the event log. |
| device absent | INF/binding failure | Not a caps result. Send `setupapi.dev.log`. |

**None of these outcomes can damage the target.** Worst case the adapter fails
to start, which is the driver's default behaviour anyway.

---

## 6. Afterwards

Set `AgxwStartMode` back to `0` (or remove the value) and restart the device.
The probe adapter has no reason to persist, and leaving a render adapter
published that cannot render is the exact condition the fail-closed default
exists to prevent.
