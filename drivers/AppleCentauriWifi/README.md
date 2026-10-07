# AppleCentauriWifi

J714s/M5 Pro Native27 candidate: Alpha ACIPC, WPA2/CCMP, and a NetAdapterCx adapter with explicit admin controls. Windows WLAN Settings integration remains unfinished.

The frontend binds a software child exposed by AppleCentauriControl and uses
its versioned native transport for BAR access, interrupts and DART ownership.
It builds and links for ARM64 against WDK 26100.6584. The v13 Wi-Fi frontend
with core v14 passed hardware scan, WPA2 association, DHCP, IPv4/IPv6 interface
creation, source-bound gateway/public pings, and a DNS-based HTTP transfer on
October 7, 2026 (`windows-n1-control-v25-receive-filter`). This is a single-boot
transport result; throughput, power transitions and native WLAN integration
remain unqualified.

Read [current implementation and limits](../AppleCentauriCommon/WINDOWS.md).
