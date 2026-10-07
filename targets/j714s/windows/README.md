# M5 Pro J714s Windows bring-up

This explicit source profile preserves the J714s/T6050 Windows hardware work
alongside the newer M2 implementations on `dev`. Its HAL, storage, power and
input sources were developed on older branches with different transport ABIs;
they must not replace the shared M2 drivers without integration and testing.
The N1 drivers are new and live directly under `drivers/AppleCentauri*`.
Consolidating the duplicated platform sources behind shared frontends remains
follow-up work. The profile is not selected by the shared solution by default.

## Build

Use clang-cl, clang, lld-link, llvm-readobj and the ARM64 WDK/SDK NuGet packages
10.0.26100.6584 (KMDF 1.33, NetAdapterCx 2.5). Set `WDK_ROOT` and `SDK_ROOT`
to their extracted `c` directories, then run:

```sh
OUT_DIR=/path/to/output targets/j714s/windows/build.sh all
# Or select Control, Wifi, Bluetooth, aic-halext, apple-mtp-hid-m5,
# apple-serial, apple-nvme, apple-smc-m5, apple-smc-battery,
# apple-kbd-backlight, apple-cpufreq-pep.
```

These are unsigned builds. They do not install, sign, deploy or write a disk.
The scripts create case aliases in the extracted Microsoft header directories;
use writable dependency copies. `WINDOWS_DEPS_ROOT` optionally selects the
NuGet parent directory layout used by individual build scripts. PEP is a
kernel service built separately from the older AppleCpuFreq KMDF project.
No proprietary firmware, Realtek package, signing key, Windows image or private
network configuration is included. Realtek ARM64 Ethernet uses a separately
obtained vendor package with the Mu/x1n1 USB host path.

NVMe uses asynchronous requests in this profile, with the existing read-only
validation default. The write path is present but internal-disk installation,
write durability and sustained concurrency are not qualified by this release.
Do not infer those results from a successful build.

## Hardware status as of 2026-10-07

The associated stack is `aurora-silicon/x1n1:windows` and
`aurora-silicon/mu:dev`. This is J714s under the SPTM hypervisor, not bare-metal
Windows. Seventeen CPUs are exposed while CPU 17 remains the monitor. Full-RAM
handoff code is included; memory stress and all-18-CPU operation are unfinished.

- Native AIC/FIQ WinPE boot and keyboard/trackpad input reached working hardware
  states; the user confirmed removal of input latency and mouse movement.
- iBoot framebuffer BGRA8 switching occurs in x1n1 before the Mu/Windows handoff;
  this is not a DCP Windows display driver.
- USB installer boots and Realtek Ethernet have worked. General hotplug,
  arbitrary-port coverage and current host Internet sharing are not fully tested.
- ANS/NVMe reached a started disk. The code includes 16 KiB DMA handling and
  asynchronous requests; the release does not qualify installation or writes.
- SMC battery/AC telemetry and keyboard backlight have been exercised. The PEP
  reached cluster requests 6/6/5 without errors on one boot; sustained DVFS,
  thermal policy, fan control and suspend/resume remain incomplete.
- N1 Wi-Fi scan, WPA2 association, DHCP, IPv4/IPv6 interface creation and a
  DNS-based HTTP fetch passed in one boot. TX submitted/completed was 332/332
  with zero failures; RX delivered 2377 with four drops and no latched fault.
  The guest had a stale clock, so HTTPS was not tested. Native Windows WLAN UI,
  reconnect, throughput, soak and safe DMA teardown are pending. Automatic
  initialization subsequently passed two cold boots using `tools/internal/n1`;
  association remains a separate private manual request.
- Bluetooth standard local-radio discovery passed during Wi-Fi traffic.
  Pairing, HID/audio profiles, SCO transport and suspend/resume are not qualified.

`n1-qualification.json` is a redacted result summary with hashes of locally
retained original receipts. The raw logs are not part of this repository.
`import-source-sha256.json` records the source import before build-script path
cleanup. `publication-builds.json` records the host-only ARM64 build artifacts;
those fresh binaries have not been hardware-tested as a new combined release.

The driver directories retain earlier documentation and failure matrices for
provenance. This file and the current N1 hardware section take precedence over
historical success claims or old platform instructions within that snapshot.
