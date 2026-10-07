# N1 WinPE startup helper

`ControlStartup.exe` performs the existing cold ROM/port-reset/runtime/expose
sequence once, checks the versioned control status after each transition, then
waits for a configured Wi-Fi radio and the standard Bluetooth local-radio query.
It does not scan, associate, store credentials, install packages or reset a
previously initialized radio. All mutating controls are issued once. Read-only
readiness polling is bounded at 30 seconds per transition; the driver's own
synchronous firmware-call deadlines still apply.

Build on Linux using the same ARM64 SDK/WDK headers as the drivers:

```sh
WDK_ROOT=/path/to/wdk/c SDK_ROOT=/path/to/sdk/c OUT_DIR=/path/to/out \
 tools/internal/n1/build-startup-linux.sh
```

`startup-winpe.cmd` is the RAM-only integration entry point. It expects the
qualified Control/Wifi/Bluetooth driver packages, catalog installation scripts,
standard Bluetooth inbox dependency, diagnostic helpers and private signing
tools staged under `X:\mtp`, and this executable at `X:\n1\ControlStartup.exe`.
Those private/test artifacts are not redistributed by this source directory.
The command acquires `X:\n1\startup-attempt` before touching packages. A failed
attempt deliberately keeps that marker; recovery requires a new RAM boot.
Success/failure markers and stage output stay under `X:\n1`.

Launch it after MTP/input initialization and **before** the existing synchronous
USB network initialization in `startnet.cmd`:

```bat
start "" /b cmd.exe /c "X:\n1\startup.cmd > X:\n1\startup.log 2>&1"
call X:\usb3\initialize.cmd > X:\usb3-net.log 2>&1
```

The revised ordering passed two cold boots on J714s. Both reached a ready Wi-Fi
radio, successful scan and standard Bluetooth local-radio discovery without
serial driver uploads or firmware initialization commands. The first also passed
private manual WPA2 association, DHCP, source-bound pings and DNS-based HTTP.
Both captures had zero bugcheck parameters. `startup-qualification.json` records
the results and original receipt hashes; `STARTUP-FAILURES.md` explains the
initial boot-order failure. This helper does not complete native Windows WLAN/WiFiCx,
reconnect, suspend/resume or Bluetooth pairing/profile support.

## Bluetooth scan diagnostic (host-built, not hardware-qualified)

Pass `BluetoothClassicScan` as the build script's argument to build the scanner.
It requests a new Classic inquiry through `BluetoothFindFirstDevice`, reports
results and errors, and never pairs or connects. It loads the matching system
`BluetoothApis.dll` provider (whose exports were inspected in the donor image),
with the documented `bthprops.cpl` entry point as fallback. These user-mode
components are absent from the current WinPE baseline and must be staged from
the matching Windows image; they are not redistributed here. An empty result is
not proof that over-the-air discovery works.

[Microsoft's API documentation](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothapis/nf-bluetoothapis-bluetoothfindfirstdevice)
distinguishes this Classic enumeration API from the WinRT APIs required for BLE.
The BLE advertisement watcher and real-device scan/pairing tests remain pending.
