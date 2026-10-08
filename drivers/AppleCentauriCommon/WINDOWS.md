# N1 Windows continuation — October 7, 2026

The current J714s/M5 Pro candidate connects the Wi-Fi and Bluetooth frontends
through `CentauriNative.h` to `AppleCentauriControl/CentauriTransport.c`.
The core binds the physical PCI functions; it explicitly exposes software
children `AURORA\CENTAURI_ALPHA` and `AURORA\CENTAURI_BETA` after CCHI startup.
The frontends borrow their BARs, receive interrupt notifications and allocate
DART-backed memory through independently retained core leases. They no longer
query the original September platform interface below.

Core v14, Wi-Fi v13 and Bluetooth v5/v6 passed the scoped hardware results recorded
below. They build and link as ARM64 KMDF images with warnings as errors.
The software children advertise a PNP bus, not a PCI interface they do not
implement. The one-attempt WinPE startup helper requests ROM reset, runtime
startup and child exposure automatically, then verifies both radio frontends.
See [startup and scan qualification](../../tools/internal/n1/README.md).

`CentauriService.c` replaces the radio polling timers with interrupt-driven
work items. Startup/command waits use events and bounded deadlines. DMA
publication is recorded before programming addresses; published allocations
and their owner references remain quarantined until cold reset. Safe runtime
quiescence, resume, repeated association and removal are unfinished. This
candidate is not a production power-management implementation.

The Native27 Alpha window is 32 MiB. The five-byte start-interface command
uses the firmware defaults; the older forced TLV385 identity diagnostic is
removed. Scan uses explicit channel/options/wildcard TLVs; association uses
a raw PMK and 14-byte MLD defaults without the older passphrase TLV313.
The initial regulatory scan profile covers CA non-DFS 2.4/5 GHz channels;
DFS, 6 GHz and additional host regulatory profiles remain to implement.
The target-private package supplies factory MAC identities and user-confirmed
country CA. Shared source INFs contain neither those identities nor credentials.

Wi-Fi currently exposes NetAdapterCx Ethernet framing with admin controls,
not Windows WLAN Settings. `CentauriWifiInspect.c` provides built serial-friendly
status/scan tools; `CentauriWifiControl.c` is the interactive credential utility.
Bluetooth exposes a BTHX HCI child. The separate v13 WinPE bundle carries the
inbox BthMini/BthPort package; its original Microsoft catalog is registered and
verified before driver exposure. The child starts, and the standard Windows
local-radio query returns the controller identity and features. Pairing,
profiles, audio and power transitions remain unqualified.

The original prototype notes below document its starting contract and
provenance; references there to an absent provider, 16-MiB Alpha window,
polling, PCI-bound frontends or 12-byte Native27 MLD defaults are historical.

## Native frontend hardware results

`windows-n1-control-v25-receive-filter` qualified scan, WPA2 association,
DHCP, IPv4/IPv6 interface creation, source-bound IPv4 gateway/public pings
(3/3 replies each), and a DNS-based WinHTTP GET returning status 200 and the
expected 22-byte body. The post-HTTP sample recorded 332 submitted/completed
transmits, zero transmit failures, 2,377 delivered receive packets and four
receive drops. The radio remained healthy and no Windows bugcheck was captured.
The Bluetooth local-radio query passed concurrently. The credential request
was deleted from the WinPE RAM disk. Run-local `frontend-qualification.json`
hashes the evidence; no internal SSD operation was performed.

The working M2 `dev` reference at `cdf6af2dd344b6fef40b42029b4302b837af0875`
provided the Windows receive-filter contract and the `ndis5` binding edge.
Omitting receive-filter capabilities prevented TCP/IP from creating an IP
interface even though NDIS had a connected adapter. Registering the standard
station filter set and callback resolved that failure on the v25 boot.

Earlier v22/v24 tests separated two defects: unconditional idle doorbells
were followed by Alpha leaving execution stage 2; notifying only when indices
advanced allowed association. Unconditional NetAdapterCx queue notifications
also created an empty-work feedback loop. The corrected queue path measured
13 drain calls before scanning versus 113,759 previously, with no polling timer
or reduced queue capacity. These counts are not throughput measurements.

Native Windows WLAN/WiFiCx integration, repeated connection
lifecycle, sustained throughput, suspend/resume and safe runtime DMA quiescence
remain unfinished. HTTPS was not tested; the guest clock still used the older
WinPE baseline date. The following early-run notes are historical.

Automatic startup passed two cold boots with v5 and subsequent v6 boots.
Bluetooth v6 passed repeated standard Classic discovery with a real peer and
successful HCI inquiry replies. Completing WinPE's `bthserv` runtime and all 17
activation registrations allowed BLE scan start/stop to reach N1 successfully;
the LE Enumerator also starts. Restoring the missing advertisement-section
`InProcHandler32` COM registration on v35 then produced 108 and 123 BLE
callbacks in consecutive scans. ETW had identified `0x80040154` while unpacking
the sections before that change. The minimal fix passed subsequent cold-image
discovery. Removing a redundant PnP restart and waiting for the already-bound
cold owner also passed two automatic boots, with BLE and Classic discovery on
both. No transport workaround was needed.
These results do not qualify pairing, profiles, simultaneous network throughput,
or radio power/removal transitions.

The v12/v2 run started the Bluetooth parent, opened Beta rings at exec2/IPC2,
and enumerated its HCI child. Wi-Fi failed AddDevice with STATUS_NOT_SUPPORTED
before publishing its DMA context. The v13 Wi-Fi candidate added startup
phase/status recording and the required NetAdapterCx INF fields. It narrowed
that failure to NetAdapterCreate; changing physical-medium metadata to1 in
RAM did not change the failure. No Wi-Fi scan/association has been reached.

The repeated v13 boot left Beta at IPC0 with device-configuration error after
allocating and then freeing one unpublished buffer. Source inspection found
a shared validation bug: CPU VA was required to be16-KiB aligned even though
Windows maps physical/device-aligned storage using4-KiB virtual pages. The
source now validates CPU page alignment separately from16-KiB device alignment.
This correction is built for a new candidate, not yet hardware-qualified.
Neither captured run reported a bugcheck. Both were returned through verified
cold resident recovery with N1 held in reset. Bluetooth HCI transactions,
connectivity, performance and power-cycle stability remain unqualified.

## Original September prototype (historical; superseded below where noted)

Original September status (superseded by the October build results below):
this was an **unbuilt, untested source prototype** for Mac17,3 / J813 / T8142,
using the N1 25G76 protocol learned during native Linux bring-up. No driver
has been installed, loaded, signed, packaged or exercised on hardware for this
change. No build, test suite, verifier or host harness was run. The live Linux
session, resident bootloader, firmware files and existing Broadcom drivers were
not changed.

**This is not yet a loadable, complete Windows wireless solution.** The
platform/Control/DART provider described below still needs implementation and
integration. Without it, both drivers fail preparation before publishing DMA
addresses. Wi-Fi uses an explicit configuration utility and an Ethernet-framed
NetAdapterCx adapter; it does not yet integrate with Windows WLAN Settings.

## October 7 host-side continuation

`CentauriWifiRxCore` now implements the current Linux Alpha receive-frame
slice contract, including Native27 extended prefixes and the deliverable bit.
`CentauriWifiRadio.c` uses it without adding a packet copy or changing queue
ownership. The portable tests pass under ASan/UBSan, covering legacy and
extended Ethernet slices, boundary cases and 100,000 malformed completions.
The codec also compiles to a Windows ARM64 COFF object. The full driver,
Control/DART provider, M5 firmware boot and Windows WLAN integration are still
unqualified; the September status below describes the original prototype.

Both complete kernel drivers now compile with warnings as errors and link as
ARM64 native KMDF images against WDK/SDK 26100.6584. The Wi-Fi build uses
NetAdapterCx 2.5 and corrects the connected-link initialization to its six-argument
API, advertising no unsupported Ethernet PAUSE/autonegotiation capability.
Build script: `build-linux.sh Wifi` or `build-linux.sh Bluetooth`. The unsigned
binaries and resolved INFs passed PE architecture/subsystem/import inspection;
this is build evidence only. Neither driver has a platform provider or has been
loaded on hardware. No N1 files were added to the completed installer USB.

## Source included

| Component | Implementation |
| --- | --- |
| `Centauri.h`, `Centauri.c` | KMDF resource and PCI identity checks; versioned platform lease; ACIPC context creation; bounded main messages with tag, length and status checks; little-endian wire access; FIFO ownership; explicit DMA quarantine on unconfirmed shutdown. |
| `../AppleCentauriBluetooth/AppleCentauriBluetooth.c` | Native Beta ring configuration; command/event, classic ACL and LE ACL transport; BTHX version/capability/read/write handling; cancellable read queues on the HCI child PDO; polling; startup and connection translations. |
| `../AppleCentauriWifi/CentauriWifiRadio.c` | Alpha command, response, event, management and packet rings; scanning; WPA2/CCMP single-link association; station/link addresses; RX buffer recycling; bounded TX and coalesced completion handling. |
| `../AppleCentauriWifi/AppleCentauriWifi.c` | NetAdapterCx packet queues, fragment copying, queue notification/cancellation, link indications and administrator-only configuration controls. |
| `../AppleCentauriWifi/CentauriWifiControl.c` | User-mode status, scan, connect and disconnect utility. Interactive passphrase input, PBKDF2 derivation and explicit clearing of passphrase/PMK copies. This file is not linked into the kernel driver. |
| Driver `.vcxproj` / `.inx` files | Separate ARM64 KMDF projects and PCI identities 106b:1902 / 106b:1903. No default firmware, identities, credentials or installation automation. |

## Hardware lessons represented in source

The shared transport uses a 0x300 context with four independent index arrays.
Alpha has 192 TR / 234 CR entries, a 16-MiB window and a reserved 5-MiB scratch
region at +8 MiB. Beta has 22 TR / one CR entry and a main completion footer
of four words. Beta doorbells carry the producer value and select a ring by
register offset; Alpha's ring doorbells carry 1. These are different contracts.

Wi-Fi includes the ten-byte clientdata extension on every data-ring open,
CR76/vector192 for transmit completions and CR15/vector207 for receives. TX
uses the normal TR25 queue, carries native preparation **4 in bits 17:15**,
and treats the completion cookie as the last entry in a coalesced batch. The
low byte of the inline completion word supplies TX status. RX validates the
legacy and Native27 extended-prefix bounds before stripping the measured
padding. It does not claim
checksum offload or send CPU addresses to the device.

The station identity is sent to configure-interface and to all three address
positions in start-interface TLV385. WPA2 association includes a legal
single-PSK/single-CCMP RSN element with the observed AP capability bits,
PMF indication, the measured 14-byte Native27 non-MLO defaults, and the five nonzero
supplicant timer values (260/6000/2000/15000/300). The PMK and passphrase are
not printed or returned by a status request. Command bit 30 is excluded from
response identity matching but preserved for asynchronous teardown. Link-up requires successful ConnectComplete;
an association event or accepted connect command alone is insufficient.

Bluetooth configures all 15 native ring resources. BTHX carries only HCI
commands/events and ACL. LE ACL is routed by connection handle onto rings
4/10, while classic ACL uses 2/8. Known trailing Airship ACL attributes are
excluded from the HCI payload. Other receive rings are drained without
advertising an unsupported Windows consumer.

The first Reset issued by BthMini triggers the native startup sequence:
WriteBdAddr `fc06`, InitDone `ff0b` (16 bytes of ff), SetRandomSeed `fe44`
(24 CNG random bytes), actual HCI Reset, proprietary features `ffa3`, and
HostAwake `fda0` (`00 00`). Internal command responses stay inside the driver;
the actual Reset completion is returned to BthMini after startup. The native
Create Connection `ff7b` translation requires feature bit 9. Only the matching
pending Command Status is translated back to `0405`; status and credit bytes
are preserved. Connection types f0/f1 are normalized to ACL.

## Required platform provider — not implemented here

`GUID_CENTAURI_PLATFORM_INTERFACE` is a new kernel-only query interface. It
must be supplied below each radio function (for example by the N1 PCI bus
integration or a lower filter coordinated with the Control driver). A sibling
Control FDO alone does not automatically answer a radio's query-interface IRP.
There is currently **no provider of this GUID in the repository**.

The interface definition is the implementation contract, not a fake success
path or a configuration switch that enables physical-address DMA:

1. Match J813, chip 0x8142 and the 25G76 firmware profile. Identify the actual
   PCI requester IDs and per-function DART domains from platform enumeration.
2. Own Control's ROM/preboot/boot transition, signed FTAB delivery, secondary
   images, `mswc`/`mswb`/`msww` memory-swap handoffs and CCHI initialization.
   Keep Control and its allocations alive while either radio holds a lease.
3. `Acquire` returns exclusive ownership of a radio in exec=2, IPC=0, with no
   earlier DMA context still active. It must reject an incompatible or already
   owned function; it cannot adopt Linux's live DMA context.
4. `Allocate` returns coherent/noncached CPU storage and a 16-KiB-aligned
   **device-visible DART address**, plus an opaque allocation token. CPU
   physical addresses are not substitutes. The provider owns all allocations
   independently of the consumer device object's lifetime.
5. `Quiesce` must prove that this function cannot issue or complete DMA. If it
   cannot, retain the lease, provider reference and every allocation until a
   platform reset makes reclamation safe. Do not reset the other radio merely
   to satisfy one client's release.
6. Only after confirmed quiescence may `Free` unmap/free and `Release` drop
   shared Control ownership. All callbacks here run at PASSIVE_LEVEL.

The existing `AppleBcmCommon/AppleDartClientAbi.h` has a T6020-specific
two-function RID/SID contract. Reusing those constants for N1's three PCI
functions would silently select the wrong mapping. This port deliberately
does not reuse that ABI. The provider, cold boot ownership and firmware
provenance verification are the next necessary implementation work; they
cannot be replaced by a successful compile of these radio consumers.

## Configuration surface and current limits

The device hardware registry keys must contain separately provisioned
`WifiAddress` (six bytes, unicast), `WifiCountry` (two uppercase ASCII country
bytes), and `BluetoothAddress` (six bytes in display/network byte order).
They are REG_BINARY values on the corresponding devices. No shared address
or assumed country is installed. A stable Bluetooth identity is required for
bond reuse; the Linux session's temporary address and private link keys are
not imported. Selecting an actual country does not bypass firmware limits.

The Wi-Fi utility opens `\\.\AppleCentauriWifi`. It offers `status`, `scan`,
`connect`, and `disconnect`. `connect` scans, asks for a network from that
fresh result and reads an 8–63-character ASCII passphrase without echo. It
derives the 32-byte PMK using PBKDF2-HMAC-SHA1 with 4096 iterations and the
SSID bytes as salt. Once the driver reports link-up, Windows owns DHCP/IP.
The utility does not install the driver, change boot settings or save secrets.

An explicit successful disconnect permits another scan and association in the
same device session. Asynchronous command acknowledgements wait for event 4,
and outstanding TX ownership must return within the five-second teardown
deadline. The driver retains the existing DMA rings and indices. An ambiguous
teardown disables further association until platform recovery. A TX generation
check under the existing FIFO lock prevents packets gathered across a link
transition from entering the next connection.

The driver supports 2.4/5-GHz WPA2-PSK/CCMP only. Automatic reconnection, WifiCx/WDI,
Windows WLAN profiles, WPA3, enterprise authentication, roaming, 6 GHz/MLO,
power save, wake and suspend/resume remain outside this implementation.
The NetAdapterCx capability ceiling is 1 Gbit/s; the live link speed is reported
unknown, not claimed as a measured rate. Packet-copy acceptance and actual
firmware TX completions are separate counters.

Bluetooth supports only the first controller Reset and one D0 session. SCO,
ISO, audio streaming, wake, idle and resume are not advertised. BthMini's
acceptance of those capability declarations remains untested. Auxiliary
audio ring allocation is not audio support. Paired-device/profile behavior
under the Windows Bluetooth stack has not been established.

## Build and later qualification

The projects target WDK/SDK 10.0.26100.0, KMDF 1.33 and ARM64. Wi-Fi uses
NetAdapterCx 2.5; Bluetooth links kernel CNG. Open the `.vcxproj` files in an
appropriately configured Visual Studio/WDK environment or invoke MSBuild with
`Configuration=Debug` and `Platform=ARM64`. There is no claimed build result.
Build `CentauriWifiControl.c` separately as a Windows console application,
linking `bcrypt.lib`. No test/build/install command is run by opening these
source files.

When testing is authorized later, first complete the platform provider and
review the DMA/reset ownership boundary. Then perform WDK compilation and
INF validation, host protocol tests, KMDF/NetAdapterCx lifecycle and cancellation
checks, and scoped hardware qualification. The first hardware gates should
include startup failure cleanup, RX/TX wraps and batch completions, DHCP,
Bluetooth startup/ACL/LE routing, and Wi-Fi/Bluetooth coexistence. Boot and
deployment procedures must be selected from the then-current target state.

## Provenance

New Windows implementation files carry MIT SPDX headers. The Linux code was
consulted to identify wire fields and observed behavior; its implementation
was not copied into these drivers. This was not a formal clean-room process.
Independent Windows code uses KMDF, NetAdapterCx and BTHX ownership models.
No Apple firmware, decompiled binary, capture, key, password, Windows library
or Microsoft sample source is redistributed by this change.

Reference snapshot:

| Repository / file | Revision or SHA-256 |
| --- | --- |
| `https://github.com/aurora-silicon/AuroraSilicon.git` | `2abcfda2c53baa825236c3733208f28e623775df`, j813, pre-existing dirty research documents retained |
| `https://github.com/aurora-silicon/linux.git` | `5166f70674ecfde15685090f0672c5eea23b7ace`, j813, with local Bluetooth changes |
| Linux `drivers/bluetooth/btcentauri.c` (GPL-2.0-only) | `a4ef409d9418a6451f98c600d17e4c8b7e807b8f2804789123d75e9fb7ed98fe` |
| Linux `drivers/net/wireless/apple/centauri/centauri_wifi.c` (GPL-2.0-only) | `83dcbd3ff09d39d1a8eff61c33dc7a8de09a3d7407d2ee77e2638e7a3171e259` |
| Linux `drivers/net/wireless/apple/centauri/centauri_ipc.c` (GPL-2.0-only) | `a74d36556bf7e891927344e15bbc8cec7d4156453acc554540d07b84358c8842` |

Primary local behavioral evidence is `j813-linux/N1-DATA-RINGS.md` and
`j813-linux/N1-BLUETOOTH.md` in the enclosing workspace, including the later
pairing/encryption sections that supersede the older Bluetooth top summary.
The canonical Linux source is the `j813-linux/linux` worktree, not the older
`j813-linux/n1` prototype. The Broadcom MIT sources at the AuroraSilicon revision
above supplied Windows API usage patterns, not their transport, boot or DART
implementation. Those existing files and notices remain unchanged.

Microsoft API references used for the Windows boundary:

- [BTHX HCI read/write context](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/ns-bthxddi-_bthx_hci_read_write_context)
- [Bluetooth transport headers](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/)
- [NetAdapterCx queue lifecycle](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/transmit-and-receive-queues)
- [Receiving packets and returning ownership](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/receiving-network-data-with-net-rings)
- [Queue cancellation](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/canceling-network-data-with-net-rings)
- [WifiCx adapter creation, for the later WLAN integration](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wificx/nc-wificx-evt_wifi_device_create_adapter)

Source/header checks above are a human-readable engineering provenance record,
not a license-compatibility certification or binary-distribution approval.
