# AppleCentauriWifi

J813/N1 Windows kernel prototype: Alpha ACIPC, WPA2/CCMP association,
packet DMA and a NetAdapterCx adapter with explicit configuration controls.
It does not yet provide WifiCx or Windows WLAN Settings integration.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation. The Control/DART core, PCIe reset
core and KMDF adapter compile with the AppleCentauriBus owner and its hardware
callbacks. Mu ownership handoff and Windows runtime qualification remain. The kernel
driver builds for ARM64 and passes the command-level build E2E. It has not
been installed or run on hardware. The same build now produces an ARM64
`CentauriWifiControl.exe` for explicit status, scan, connect and disconnect.
The utility requires an administrator's interactive Windows console for
association; it accepts no password argument or password file. Its real
command flow is exercised offline, while Windows/firmware execution remains
unqualified. See [build, provisioning and acceptance](../../docs/j813-wifi-control-integration.md).

The scan backend now has nonblocking begin/step/cancel operations and retains
bounded raw beacon/probe frames for the real WDK scan TLV encoder. The legacy
CLI remains synchronous and rejects scans while connected; native WifiCx
registration remains disabled. See [the scan contract and replay](../../docs/j813-wifi-async-scan.md).
