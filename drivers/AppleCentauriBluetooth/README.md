# AppleCentauriBluetooth

J714s/M5 Pro Native27 candidate: Beta ACIPC and BTHX HCI transport. Inbox BthMini/BthPort integration, pairing and radio traffic remain unqualified; SCO/ISO/audio and resume are unfinished.

The frontend binds a software child exposed by AppleCentauriControl and uses
its versioned native transport for BAR access, interrupts and DART ownership.
It builds and links for ARM64 against WDK 26100.6584. The v2 frontend and v12
provider are not yet hardware-qualified together.

Read [current implementation and limits](../AppleCentauriCommon/WINDOWS.md).
