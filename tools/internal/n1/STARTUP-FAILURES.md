# WinPE N1 automatic-start gates

Record before implementing the orchestrator (2026-10-07):

- Concurrent or repeated startup could reset a device after DMA publication.
  Acquire one boot-local directory marker before package installation; never
  remove it or retry mutating operations after failure.
- The control interface disappears during PCI re-enumeration. Close the handle
  immediately after the accepted reset request; reopen for each status sample.
- An accepted reset request is not completion. Require request state 2/status 0,
  control phase 5, both exact radio identities and both ready flags.
- A mismatched status layout can misinterpret state. Require the full byte count,
  structure size and version before reading fields.
- Stale or previously published state must not trigger a second ROM/runtime boot.
  Require fresh phase 3 with no prior attempts/publications before the first call.
- Driver/PnP/firmware initialization can fail. Check every mutation, then its
  postcondition; use bounded read-only readiness polling, not mutation retries.
- Command failure must remain visible without blocking the serial or local shell.
  Write stage/error logs and a RAM failure marker from a background process.
- Successful child exposure is not a ready network interface. Query the Wi-Fi
  ABI and require ready, configured country and no fault; query Bluetooth using
  the existing standard local-radio inspector before reporting script success.
- Credentials and association policy must not enter a startup image. Startup
  stops with radios ready; private association uses the existing RAM-only helper.

E2E gate: cold RAM boot with no frontend serial uploads, startup completion marker,
standard radio discovery, Wi-Fi scan/association/IP/HTTP, and captured bugcheck
state. Repeat on another cold boot before calling startup reliable. Any new
failure stays a candidate; retain the v13/manual baseline.

## First automatic boot (v26)

WinPE and serial command handling remained live with zero bugcheck parameters.
No N1 startup log or attempt directory existed. The preceding synchronous USB
initialization call had not returned; its log ended after Realtek installation
and DrvLoad output, before the network/reporting tail. The next command in that
script is `wpeutil InitializeNetwork`; the exact process wait was not captured.
The candidate now queues N1 after input initialization and before that USB call.
This preserves one N1 owner and allows independent network startup to progress.
The revised ordering requires another cold-boot test.

## Revised ordering (v27 and v28)

Both fresh RAM boots completed automatic ROM/reset/runtime/expose, Wi-Fi
readiness, a scan and standard Bluetooth local-radio discovery. The v27 boot
also passed manual association, DHCP/IP/DNS/HTTP with 188/188 TX completions,
zero TX failures, 721 RX deliveries and zero drops. Both bugcheck captures
were zero. These results close the cold-start ordering gate only; Bluetooth
remote discovery, pairing and lifecycle behavior require their own tests.
