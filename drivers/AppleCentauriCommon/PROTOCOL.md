# Centauri ACIPC transport — reference

The register map, doorbell layout, execution-stage model and ring inventory for
the three PCIe functions of the J813 wireless part (`centauri`, Apple `t2026`).
Companion to [`README.md`](README.md), which
covers identity, bus topology and the Windows mapping.

**Verdict, up front:** Apple ships a machine-readable description of this
transport in `AirshipDK.framework`. Every offset, doorbell and ring in this
document is transcribed from that description by
`tools/decode-centauri-acipc-plist.py`, not reverse-engineered. The *transport*
is therefore a known quantity. The *payloads* on the Wi-Fi command rings are
not, and nothing here has been validated against silicon.

## 1. Scope, and how to read the evidence labels

| Label | Means |
|---|---|
| **MEASURED** | Decoded from Apple's own plists on the build host, or read from `AirshipDK`'s C++ symbols and decompilation. |
| **DERIVED** | Inference from the above, with the inputs shown. |
| **UNKNOWN** | Not established. Named so it stays named. |

Sources, all read on the build host (macOS 27.0, build 26A5388g):

- `/System/DriverKit/System/Library/PrivateFrameworks/AirshipDK.framework/t2026-Centauri{Control,Alpha,Beta}.plist`
  — the interface description. `_AlphaPrimeFPGA` / `_BetaPrimeFPGA` variants
  describe pre-silicon bring-up boards and are **not** authoritative for J813.
- `AirshipDK` (990,920 bytes), `CentauriControl`, `CentauriBeta`,
  `CentauriAlpha`, `CentauriManager`, `WLANACIAdapter` — extracted from the
  DriverKit shared cache with `ipsw dyld extract`, imported into the Ghidra
  project `centauri`.
- `com.apple.driver.AppleCentauriManager` (261,528 bytes) — carved from the
  J813 kernelcache with `ipsw kernel extract`.

Regenerate every table below with:

```sh
python3 tools/decode-centauri-acipc-plist.py --format report
python3 tools/decode-centauri-acipc-plist.py --format json   --out build/j813-centauri/acipc-interface.json
python3 tools/decode-centauri-acipc-plist.py --format header --out build/j813-centauri/ntasi_centauri_acipc.h
```

## 2. Model

MEASURED, from the `ashp::acipc` C++ symbols in `AirshipDK` (`ashp` = Airship).
The implementation decomposes into these classes, which is a good guide to what
a Windows port needs:

| Class | Role |
|---|---|
| `acipc_driver` | Owns `main_ipc_state_machine`, exec-stage and IPC-stage transitions, interrupt/notifier setup, sleep. |
| `boot_controller` / `boot_manager` | Firmware image delivery per boot IPC stage. |
| `context_controller` | The context block: arms the TR and CR index vectors. |
| `ring_manager`, `tr_controller`, `cr_controller`, `ring_pool`, `tr_ring`, `cr_ring` | Transfer and completion rings. |
| `doorbell_coordinator`, `doorbell_controller`, `doorbell_participant` | Doorbell registration and moderated updates. |
| `memregion_manager`, `memregion_controller` | Shared memory regions. |
| `messenger`, `transfer_queue`, `completion_mirror` | Message plumbing. |
| `config::*` | Parses the plists. Its member types (`device_register_spec`, `doorbell_spec`, `exec_stage_spec`, `main_ipc_stage_spec`, `transfer_ring_spec`, `completion_ring_spec`, `boot_ipc_stage_spec`, `auxiliary_context_spec`, `memory_region_spec`) mirror the plist keys exactly — confirming the plists **are** the schema, not a summary of it. |

54 source-file names are recoverable, including `acipc_driver.cpp`,
`boot_controller.cpp`, `context_controller.cpp`, `ring_manager.cpp`,
`doorbell_coordinator.cpp` and `pci_transport.cpp`.

### 2.1 Execution stages vs IPC stages

Two distinct concepts, easy to conflate:

- **exec stage** — what the firmware is currently running. A small integer the
  driver reads from a device register and also receives as an interrupt.
- **IPC stage** — which transport configuration is active. Each exec stage
  optionally names an IPC stage; the register set, doorbells and legal rings all
  come from the IPC stage.

MEASURED exec-stage values:

| Stage | Control | Alpha (Wi-Fi) | Beta (BT) |
|---|---|---|---|
| `rom` | 0 | — | — |
| `boot` | 1 | — | — |
| `os` | 2 | 2 | 2 |
| `abort` | 3 | 3 | 3 |
| `preboot` | 4 | — | — |
| `lpm-boot` | 6 | — | — |
| `lpm-os` | 7 | — | — |

DERIVED: only **Control** has ROM/preboot/boot and low-power-mode stages. Alpha
and Beta expose just `os` and `abort`, so they are brought up *by* Control
rather than booting independently. That matches
`AppleCentauriManager`'s role as the single kernel-side owner that launches all
three dexts.

MEASURED, `ashp::acipc::acipc_driver::change_to_exec_stage(unsigned int)`
decompiled at `0x18029dc3c`: on a stage change the driver looks the value up
(`find_exec_stage_with_value`), then either enters the stage's IPC stage
(`change_to_ipc_stage`) or tears the current one down
(`teardown_current_ipc_stage`); it then closes every transfer ring, completion
ring, context and memory region **not supported in the new exec stage**
(`is_cr_supported_in_current_exec_stage` → `request_tr_close` /
`request_cr_close` / `request_context_close` / `request_region_unmap`), and
finally publishes the value via `driver::update_exec_stage`. An unknown value
is a hard error ("no exec stage found for value %u").

### 2.2 Bring-up vocabulary

MEASURED, log format strings in `AirshipDK`. These name the steps in order and
are the best available description of the handshake:

```
copying peripheral info, initial exec stage value=%u
exec stage reg value=%u
exec stage interrupt occurred: value %u
change to exec stage %s (%u) from %s
adding boot controller for ipc stage %s
image sent for ipc stage %s          /  image has already been sent
ipc status=%u  /  new ipc status=%u  /  ipc status invalid
ipc handshake complete               /  IPC handshake timer expired
marking driver state as running; trigger IPC driver exit_reset
```

Related config knobs: `ipc_running_timeout` (2000 ms on all three functions),
`ipc_handshake_timeout_occurred`, `ipc_reset_occurred`,
`ipc_status_interrupt_occurred`, `ipc_power_on_timeout_ms` /
`ipc_power_off_timeout_ms` (2000), `device_power_on_timeout_ms` (5000),
`device_power_off_timeout_ms` (15000).

**UNKNOWN:** the numeric `ipc_status` values and their meanings. The register is
known; its encoding is not. This is the single most important gap before any
bring-up attempt.

## 3. Register map

All offsets are BAR-relative, bank 0, 32 bits wide, and all are MEASURED.

### 3.1 Control — IPC stages `os` and `lpm-os` (identical register sets)

| Register | Offset |
|---|---|
| `exec_stage` (in `device_info`) | `0x8000` |
| `ipc_status` | `0x8050` |
| `context_info_address_lo` | `0x8054` |
| `context_info_address_hi` | `0x8058` |
| `window_base_lo` | `0x4014` |
| `window_base_hi` | `0x4018` |
| `window_size` | `0x401C` |
| `sleep_control` | `0x9078` |
| `ipc_control` | `0x907C` |

IPC version `0x300`; `tr_index_count = 13`, `cr_index_count = 1`.

### 3.2 Alpha (Wi-Fi) — IPC stage `os`

| Register | Offset |
|---|---|
| `exec_stage` | `0x0008` |
| `ipc_status` | `0x000C` |
| `context_info_address_lo` | `0x0010` |
| `context_info_address_hi` | `0x0014` |
| `window_base_lo` | `0x0018` |
| `window_base_hi` | `0x001C` |
| `window_size` | `0x0020` |
| `sleep_control` | `0x1024` |
| `ipc_control` | `0x1028` |

IPC version `0x300`; `tr_index_count = 192`, `cr_index_count = 234`;
`scratch_size = 5,242,880` (5 MiB — the only function with a scratch region).

### 3.3 Beta (Bluetooth) — IPC stage `os`

| Register | Offset |
|---|---|
| `ipc_status` | `0x0000` |
| `context_info_address_lo` | `0x0004` |
| `context_info_address_hi` | `0x0008` |
| `window_base_lo` | `0x000C` |
| `window_base_hi` | `0x0010` |
| `window_size` | `0x0014` |
| `exec_stage` | `0x0018` |
| `sleep_control` | `0x1078` |
| `ipc_control` | `0x107C` |

IPC version `0x300`; `tr_index_count = 22`, `cr_index_count = 1`.

DERIVED: the three functions use **different offsets for the same registers**.
A driver must select the map from the function it attached to; there is no
single ACIPC register layout.

**UNKNOWN:** which BAR is "bank 0" for each function. The plists index banks,
not BARs, and the mapping is not stated there. Resolve from `pci_transport.cpp`
in `AirshipDK` before writing any MMIO.

## 4. Doorbells

MEASURED. Two modes appear:

- **`index`** — one register, written with a ring index; `multi.count` gives how
  many selectors it multiplexes.
- **`shared_constant`** — a fixed `value` is written to a dedicated register to
  kick a whole group of rings.

| Function | Doorbell | Offset | Mode | Vector | Count / value |
|---|---|---|---|---|---|
| Control | `ringdb` | `0x9000` | index | 0 | 13 selectors |
| Control | `SystemEvents` | `0x906C` | index | 27 | resource `SystemEvents` |
| Alpha | `ringdb-control` | `0x1004` | shared_constant | 0 | value 1 |
| Alpha | `ringdb-data-tx` | `0x1030` | shared_constant | 18 | value 1 |
| Alpha | `ringdb-data-rx` | `0x1050` | shared_constant | 11 | value 1 |
| Beta | `ringdb` | `0x1000` | index | 0 | 16 selectors |

Moderation: Alpha's doorbells declare `min_interval_usec = 1000`; Beta's rings
declare `doorbell_moderation` of 1000 µs interval with 50 µs leeway. All three
functions declare `doorbell_timer_tolerance_us = 150`.

## 5. Interrupts

MEASURED. Every function has a `main` interrupt on vector 0 backed by an
interrupt queue. Alpha additionally splits its data path:

| Function | Interrupts |
|---|---|
| Control | `main` (vector 0) |
| Beta | `main` (vector 0) |
| Alpha | `main` (0), `control` (2), `data-tx` (3, `multi.count = 5`), `data-rx` (8), `data-rx-llw` (9) |

DERIVED: Alpha wants up to 9 MSI vectors, and `pci-bridge0` advertises
`#msi-vectors = 32` with `msi-vector-base = 0`. Vector budget is not a
constraint here.

## 6. Rings

`tfoot` / `cfoot` are `transfer_footer_size` / `completion_footer_size` in
bytes. `sel` is the doorbell selector. All MEASURED.

### 6.1 Control — 10 rings, doorbell `ringdb`

| id | Name | Resource | Size | sel | tfoot | cfoot |
|---|---|---|---|---|---|---|
| 1 | `binlogger-tx` | binlogger | 16 | 1 | — | — |
| 2 | `binlogger-rx` | binlogger | 16 | 2 | — | — |
| 3 | `cchi-tx` | cchi | 16 | 3 | 1024 | — |
| 4 | `cchi-rx` | cchi | 16 | 4 | 1024 | 1024 |
| 5 | `dbg-rx` | dbg | 16 | 5 | 256 | 256 |
| 8 | `coexlogger-rx` | coexlogger | 4 | 8 | — | — |
| 9 | `loopback-tx` | loopback | 2 | 9 | — | — |
| 10 | `loopback-rx` | loopback | 2 | 10 | — | — |
| 11 | `aonsensed-tx` | aonsensed | 4 | 11 | — | — |
| 12 | `aonsensed-rx` | aonsensed | 4 | 12 | — | — |

Resources also include `boot` and `SystemEvents`. DERIVED: `cchi` is the
substantive control channel; `binlogger`/`coexlogger`/`dbg` are telemetry;
`loopback` is a self-test; `aonsensed` is always-on sensing.

### 6.2 Alpha (Wi-Fi) — 11 rings

| id | Name | Resource | Size | Doorbell | tfoot | cfoot |
|---|---|---|---|---|---|---|
| 1 | `cmd-request` | command | 64 | ringdb-control | — | — |
| 2 | `cmd-response` | command | 192 | ringdb-control | — | — |
| 3 | `events` | events | 96 | ringdb-control | — | — |
| 4 | `management` | management | 192 | ringdb-control | — | — |
| 5 | `hw_debug` | debug | 16 | ringdb-control | — | — |
| 6 | `fw_debug` | debug | 128 | ringdb-control | — | — |
| 12 | `data-rx` | data-rx | 2048 | ringdb-data-rx | — | 16 |
| 13 | `data-rx-llw` | data-rx-llw | 2048 | ringdb-data-rx | — | 16 |
| 14 | `monitor` | monitor | 256 | ringdb-data-rx | — | 16 |
| 24 | `eapol` | eapol | 2048 | ringdb-data-tx | 16 | 16 |
| 25 | `data-tx` | data-tx | 2048 | ringdb-data-tx | 16 | 16 |

One memory region: `debug`, id 1, resource `region-debug`, exec stage `os`.
`llw` is DERIVED to mean low-latency-wireless; EAPOL gets its own ring so key
exchange is not stuck behind bulk data.

### 6.3 Beta (Bluetooth) — 15 rings, doorbell `ringdb`, selector = id

| id | Name | Resource | Size | tfoot | cfoot |
|---|---|---|---|---|---|
| 1 | `hci-tx` | hci | 5 | 260 | — |
| 2 | `acl-tx` | acl | 9 | 2592 | — |
| 3 | `sco-tx` | sco | 9 | 724 | — |
| 4 | `le-tx` | le | 17 | 256 | — |
| 5 | `lea-tx` | lea | 9 | 260 | — |
| 6 | `lla-tx` | lla | 5 | 1024 | — |
| 7 | `hci-rx` | hci | 17 | 260 | 260 |
| 8 | `acl-rx` | acl | 9 | 2592 | 2592 |
| 9 | `sco-rx` | sco | 9 | 724 | 724 |
| 10 | `le-rx` | le | 17 | 256 | 256 |
| 11 | `lea-rx` | lea | 9 | 268 | 268 |
| 12 | `debug-rx` | debug | 128 | 1024 | 1024 |
| 13 | `lmp-rx` | lmp | 17 | 260 | 260 |
| 14 | `tsi-tx` | tsi | 9 | 1304 | — |
| 15 | `tsi-rx` | tsi | 9 | 1304 | 1304 |

Beta's `mcr` (main completion ring) declares `footer_size = 16`; Control's and
Alpha's do not. A `timesync` resource is declared with no ring bound to it.

DERIVED: `hci-tx` footer 260 = 255 (max HCI payload) + 5 bytes of header/pad,
consistent with standard HCI packets carried whole. `acl` 2592 comfortably
exceeds the 1021-byte default ACL MTU, so ACL buffers are generous rather than
fragmented.

## 7. Main transfer / completion rings

Every function declares an `mtr` (main transfer ring) and `mcr` (main
completion ring), both size 16, both on the `main` interrupt. MEASURED:
Control and Beta drive the `mtr` via `ringdb` selector 0; Alpha via
`ringdb-control` with no selector. All three set `in_place = false` on the
`mtr`, while Beta's data rings set `in_place = true`.

DERIVED: the `mtr`/`mcr` pair is the control plane used to open, close and
configure the numbered rings — the numbered rings are not self-describing.

## 8. Honest status summary

| Item | State |
|---|---|
| Register offsets, all three functions | **MEASURED** from Apple's plists, regenerable. Not validated on silicon. |
| Doorbell offsets, modes, moderation | **MEASURED**, same basis. |
| Exec-stage values and transition logic | **MEASURED** — values from the plists, logic from decompiled `change_to_exec_stage`. |
| Ring inventory, sizes, footers, selectors | **MEASURED**, same basis. |
| Interrupt vectors | **MEASURED**, same basis. |
| Bring-up step order | **DERIVED** from log format strings. Ordering is inferred, not observed. |
| `ipc_status` encoding | **UNKNOWN.** Blocks any bring-up attempt. |
| `context_info` structure layout | **UNKNOWN.** Only the pointer registers are known. |
| Bank → BAR mapping | **UNKNOWN.** Must come from `pci_transport.cpp`. |
| Wi-Fi command payloads on `cmd-request` | **UNKNOWN.** Not started. |
| Anything observed on real silicon | **None.** J813 cannot enumerate the part. |
