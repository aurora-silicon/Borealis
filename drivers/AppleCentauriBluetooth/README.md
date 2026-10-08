# AppleCentauriBluetooth

J714s/M5 Pro Native27 Beta ACIPC and BTHX HCI transport. Inbox BthMini/BthPort
startup and repeated Classic/BLE discovery have passed on hardware. Pairing,
SCO/ISO/audio and resume remain unfinished.

The frontend binds a software child exposed by AppleCentauriControl and uses
its versioned native transport for BAR access, interrupts and DART ownership.
It builds and links for ARM64 against WDK 26100.6584. Core v14 and Bluetooth v6
complete automatic cold initialization. The standard Classic discovery API found
a nearby peer repeatedly, with successful controller replies and no transport
fault or FIFO backpressure. The WinPE image needs the matching inbox services,
complete Bluetooth service activation registrations and LE Enumerator as well
as the HCI kernel stack.

The v35 BLE watcher delivered 108 and 123 advertisement callbacks in successive
ten-second scans after restoring WinPE's missing `GapAdvertisementSectionProxy`
COM handler registration. Before that single registration change, it delivered
zero callbacks and ETW recorded `0x80040154` while unpacking advertisement
sections. Classic discovery still found a peer afterward, with no transport
fault, FIFO backpressure or captured bugcheck. The minimal boot image then
delivered 132 callbacks without the experimental metadata additions. Two later
cold boots with automatic startup delivered 107/116 and 129 callbacks; Classic
discovery found a peer on both. Pairing and profile qualification remain separate.

M2's extended-report
PHY correction and Linux N1's scan-response flag correction operate on the
host-owned event copy. Their bounds checks pass on the host; no extended report
has yet exercised those corrections on Windows hardware.

Read-only transport counters and standard API probes are under
[`tools/internal/n1`](../../tools/internal/n1/README.md). Qualification records
distinguish live discovery results from cold-image and pairing qualification.

Read [current implementation and limits](../AppleCentauriCommon/WINDOWS.md).
