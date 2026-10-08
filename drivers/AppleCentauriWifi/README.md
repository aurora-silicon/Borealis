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

The v14 candidate additionally passed automatic startup, connection, explicit
asynchronous disconnect, a new scan, and a second connection in the same RAM
WinPE boot (`windows-n1-control-v40-wifi-reconnect`). Both connections passed a
DNS-based HTTP response check. At the second check, all 259 submitted TX packets
had completed with zero TX failures. The existing rings were retained across
the link transition. This tests explicit reconnect, not automatic roaming or
suspend/resume. The [redacted qualification](../../tools/internal/n1/wifi-reconnect-qualification.json)
records final counters, the Bluetooth coexistence observation and evidence hashes.

Read [current implementation and limits](../AppleCentauriCommon/WINDOWS.md).
