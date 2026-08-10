# Architecture and safety model

## Ownership

There are two USB functions and exactly one owner per function:

```mermaid
flowchart LR
  CLI["abg CLI / agents"] --> RPC["JSON-RPC Unix socket"]
  RPC --> D["auroradbg daemon"]
  D -->|"direct state"| P["m1n1 proxy :121"]
  D -->|"guest state"| C["run_guest control adapter"]
  C --> HV["M1N1Proxy + ProxyUtils + HV"]
  HV --> X["dpush / win_push page-table writer"]
  D --> V["Mu console / Windows agent / KD :123"]
  D --> R["fixed-command VDM helper"]
```

The daemon never opens `:121` while an external `run_guest` or chainloader is
present. It never opens `:123` while legacy `ntasid` or the Mu UART `screen`
owns it. A managed boot closes the direct proxy, validates inputs, launches
with `--no-uart-log`, and lets the run_guest control adapter own proxy traffic.

## Hypervisor state machine

```mermaid
stateDiagram-v2
  [*] --> Disconnected
  Disconnected --> DirectProxy: device appears and no owner
  DirectProxy --> Disconnected: device resets or boot starts
  Disconnected --> GuestRunning: managed run_guest starts
  GuestRunning --> GuestPaused: interrupt, fault, breakpoint, or reset hold
  GuestPaused --> GuestPaused: debug/p/u/hv call
  GuestPaused --> GuestRunning: continue
  GuestPaused --> Disconnected: reboot or exit
  Disconnected --> DirectProxy: resident proxy appears
  DirectProxy --> DirectProxy: verified latest m1n1 RAM-chainload
```

The control socket thread does not call m1n1 objects. It queues a command and
uses `HV.interrupt()`. m1n1's hypervisor thread enters the adapter's
`run_shell`, executes the queued callable, serializes its value and captured
output, then remains paused until an explicit continue. Spontaneous faults use
the same path, so evidence can be collected before anything resumes.

Every public method remains reachable through discovery and generic calls:

- direct target: `iface`, `p`, and `u`;
- managed guest: `iface`, `p`, `u`, `hv`, and every callable loaded by the
  Windows debug module through the `debug` scope, including `win_push`.

Named CLI diagnostics are stable aliases over that generic surface, not a
reduced replacement for it.

## Transfer state and verification

```mermaid
flowchart LR
  A["windows push --transport auto"] --> C{"managed win_push?"}
  C -->|yes| P["guest pin -> win_push -> save -> SHA-256"]
  C -->|no| S["CRC-framed serial fragments -> unpack -> SHA-256"]
```

The dpush path pauses through the adapter and executes proxy calls on the
hypervisor thread. It resumes exactly once only when auroradbg created the
pause. A guest already stopped on a fault is never resumed as a transfer side
effect. Pulls never replace an existing local file.

## Boot outcomes

The public boot surface has one safe baseline: native Mu with the
`ans-gpu-wireless` profile. `--no-ans`, `--no-wireless`, and `--no-xhc2`
resolve to the corresponding GPU-on profile; no CLI or ordinary RPC path can
select a GPU-free image. `boot windows` reuses source-matched sealed artifacts,
builds changed components natively, validates, launches,
and waits on a condition for Windows or a terminal fault. `boot start` is
reserved for already-sealed artifacts.

Boot monitoring distinguishes `hv-panic`, `guest-exception`, `reset-hold`,
`windows`, `launcher-exited`, and an ordinary in-progress state. It does not
block inside a ping while faults accumulate. The secondary UART owner records
Mu console text continuously and recognizes `AGENT READY` without polling.
Bugcheck classification accepts only the debugger's explicit active record or
stop banner; mentions of `win_bugcheck()` in its startup help are not faults.

## Serial modes

The vUART has mutually exclusive modes:

- `agent`: CRC-framed, paced, retryable commands; idempotent staged file push;
- `kd`: transparent binary TCP bridge on loopback; and
- console data, which is always drained and logged when it is not a protocol
  response.

Switching to KD is explicit. Agent requests are rejected until KD stops.
Target-to-host KD bytes are always captured before forwarding, so the verified
offline decoder remains useful even without an interactive debugger client.
Transport retries keep the same sequence ID. The v3 guest caches a bounded set
of completed replies and replays them, preventing a lost response from running
an otherwise non-idempotent command twice. A partial response has its own idle
deadline, and each new agent session synchronizes the guest wall clock before
diagnostic timestamps are collected.

## Recovery policy

No generic debugging RPC silently invokes VDM. Boot is the one managed
recovery boundary: when resident m1n1 has a recorded protocol failure, it may
invoke the fixed normal `reboot` request, wait for installed m1n1/m1n2 to
publish the connection event, and then chainload. `vdm reboot` remains a
distinct operator CLI action. Boot
startup refuses to steal an unmanaged run_guest session. A managed `SYSTEM_OFF` hold is
event-driven: the hypervisor reboots, resident m1n1 is detected, and the
verified latest Aurora m1n1 is chainloaded before the service returns to direct
proxy ownership. VDM is reserved for an unusable resident proxy after normal
recovery has failed; ABG may use the protocol-compatible legacy socket only as
an explicitly reported migration backend.

The integrated helper's first boot-recovery attempt is `recover-reboot`. Its
only target-side action is the same normal reboot. If the local HPM controller
was inherited already wedged in DBMa, the helper tries to leave DBMa and may
issue exactly one local `Gaid` reset before re-unlocking and retrying that
normal reboot. It cannot select serial, debug-USB, DFU, or Recovery Mode. A
second boot-recovery attempt is plain `reboot`, so a single boot-recovery cycle
cannot loop local controller resets. The legacy migration helper remains plain
`reboot` only. Helper IPC and reconnect waits use at most five-second poll
slices, and the number and total duration of recovery attempts are bounded.

The compact m1n1 preload also owns the Windows boot-storage compatibility
boundary. It masks xHCI static-stream capability on both guest aliases and
applies the exact-image-guarded UASPStor Full64 DMA correction before device
enumeration. Identity or applicability mismatch stops the boot instead of
patching an unknown Windows image.

The service journal persists boot outcomes, target transitions, connection
changes, and PTY/vUART output as bounded JSONL. CLI followers use a condition
variable and long polling; lifecycle orchestration never depends on guessed
sleep intervals.
