# AppleCentauriWifi

J813/N1 Windows kernel prototype: Alpha ACIPC, WPA2/CCMP association,
packet DMA and a NetAdapterCx adapter with explicit configuration controls.
It does not yet provide WifiCx or Windows WLAN Settings integration.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation. The Control/DART core, PCIe reset
core and KMDF adapter compile with the AppleCentauriBus owner and its hardware
callbacks. Mu ownership handoff and Windows runtime qualification remain. The kernel
driver builds for ARM64 and passes the command-level build E2E. It has not
been installed or run on hardware; the console utility is not yet built.
