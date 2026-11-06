# AppleCentauriBluetooth

J813/N1 Windows kernel prototype: Beta ACIPC, native controller
startup, BTHX command/event and classic/LE ACL transport. SCO, ISO, audio
streaming and power-state recovery are not implemented.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation. The Control/DART core, PCIe reset
core and KMDF adapter compile with the AppleCentauriBus owner and its hardware
callbacks. Mu ownership handoff and Windows runtime qualification remain. The kernel
driver builds for ARM64 and passes the command-level build E2E. It has not
been installed or run on hardware.
