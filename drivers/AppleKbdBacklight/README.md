# Apple keyboard backlight (FPWM)

Host-tested FPWM brightness core and an ARM64 KMDF driver for Apple Silicon
internal keyboard backlights. Current target coverage is J414s. The backlight
is channel 0 of the SoC fixed
PWM block `fpwm0` — not an SMC key, not an MTP/DockChannel HID report — so
this path is fully independent of the MTP input bring-up and needs no
interrupt, DART, firmware, or coprocessor.

Status: host-tested and cross-compiled; **not hardware-proven**.  See
`drivers/AppleKbdBacklight/README.md` for the mechanism evidence and the
first-hardware-run plan.

## Windows-visible contract

`AppleKbdBacklight.inx` binds `ACPI\NTAS0051` (`\_SB.KBL0`, published by
`integration/hardware/m2-pro/project-mu/KBL.asl`).  `_CRS` must publish
exactly two memory resources, in this order, and no interrupt:

1. `fpwm0` register block (`0x39b030000`, `0x4000` bytes): CTRL `+0x00`,
   OFF_CYCLES `+0x18`, ON_CYCLES `+0x1c`.
2. `pmgr_east` power-state page (`0x290280000`, `0x1000` bytes): `ps_sio`
   `+0x1c0`, `ps_fpwm0` `+0x1e8`.

An unexpected interrupt or connection resource fails device start: the
tables and the driver would disagree about the platform.

## Driver behavior

- D0 entry raises the pinned PMGR chain `ps_sio -> ps_fpwm0` to ACTIVE with
  the exact m1n1 read-modify-write-poll sequence (shared `ApplePmgrCore`
  seam), bounded at 10000 polls.  Any failure (`DEV_DISABLE`, `PARENT_OFF`,
  timeout) fails D0 entry **before** the first FPWM register access, because
  touching an unpowered Apple SoC block can hang the fabric.
- Brightness N/255 is converted with the exact Linux arithmetic
  (`leds-pwm` duty = period*N/255 truncated; `pwm-apple` cycles at 24 MHz
  over a 40000 ns period, 960 cycles total) and written in the pwm-apple
  order ON, OFF, CTRL (cycle registers are shadowed until the CTRL write).
  Brightness 0 writes CTRL=0 (constant-low output).
- A device interface (`GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT`) exposes
  `IOCTL_APPLE_KBL_GET_BRIGHTNESS` / `IOCTL_APPLE_KBL_SET_BRIGHTNESS`
  (`AppleKbdBacklightIoctl.h`) on a power-managed sequential queue.
- The boot brightness comes from the `DefaultBrightness` service parameter
  (INF default 128) so the very first hardware boot is visibly
  self-announcing.
- D0 exit stops the PWM and restores `ps_fpwm0` to its pre-driver state.
  `ps_sio` is never lowered: the UART and other SIO functions share it.

The brightness function keys (F5/F6) arrive as HID input on the MTP
keyboard endpoint and are a separate, user-mode concern once MTP input
works; nothing here depends on them.

## Build and tests

Portable brightness/cycle arithmetic and register contract:

```sh
sh drivers/AppleKbdBacklight/tests/run-host-tests.sh
```

Cross-build the ARM64 KMDF package with the repository's macOS WDK
dependencies:

```sh
drivers/AppleKbdBacklight/build-macos.sh
```

The Visual Studio/WDK equivalent is `AppleKbdBacklight.vcxproj`.  Repo-level
contract tests: `tests/test_j414s_kbd_backlight_contract.py`.

## Provenance

- Register model: mainline `drivers/pwm/pwm-apple.c` (Dual MIT/GPL).
- Brightness scaling: `drivers/leds/leds-pwm.c` `led_pwm_set()`.
- Platform data: Asahi Linux `t600x-j314-j316.dtsi` (led-controller,
  `pwms = <&fpwm0 0 40000>`, max-brightness 255) included by
  `t602x-j414-j416.dtsi`; `t602x-die0.dtsi` (fpwm0 `0x39b030000`);
  `t602x-dieX.dtsi` (pmgr_east `0x290280000`); `t602x-pmgr.dtsi`
  (`ps_sio` `0x1c0`, `ps_fpwm0` `0x1e8`), commit
  `030248d39b401c94695c9f7df2fed630d35120cd`.
- Cross-generation corroboration: live macOS ADT `pwm0` node
  (`fpwm,s5l8920x`) with `kbd-backlight` child, `pwm-frequency` 24000000,
  `high-period + low-period = 960` cycles.
