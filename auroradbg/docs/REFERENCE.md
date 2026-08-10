# ABG CLI Reference

## Target lifecycle rule

**Never hard-reset or directly reboot a target that is running Windows.** The
normal lifecycle is a clean full shutdown:

```text
abg windows shutdown
```

`shutdown requested` only confirms command submission. Wait for ABG to report
`clean shutdown completed` after observing the guest's actual `SYSTEM_OFF`
boundary and recover resident m1n1.
Only then run `abg boot windows` again. `abg hv reboot` is for a target that is
already stopped/trapped at the hypervisor; `abg vdm reboot` is recovery of last
resort after normal proxy reconnection has genuinely failed.

## Global

```text
abg [--config PATH] [--no-autostart] [--compact] COMMAND
```

- Default: formatted JSON; `windows run`/`windows ps`: normalized plain text.
- `--compact`: compact JSON. `--no-autostart`: fail if daemon is absent.
- Exit `0`: success. Exit `1`: RPC/config/transport/validation error. Exit `2`: `boot wait`/`boot windows` ended without Windows readiness.
- Integers accept decimal or `0x`; call arguments parse as JSON, integer, then string. `--kw NAME=JSON` is repeatable.

## Service and logs

```text
abg status
abg service start|stop|methods
abg service install|uninstall|installed
abg logs [--lines N] [--stream]
abg events [--after ID] [--limit N] [--kind KIND ...] [--follow] [--timeout SEC]
```

- `logs`: combined build/boot/m1n1/Mu/Windows/reset/fault events; default 100.
- `events --follow`: persisted raw event long-poll; no shell sleeps.

**Two different console streams — do not confuse them.** `m1n1.output` is the
boot launcher's PTY (m1n1 proxy/chainload progress, artifact selection, the
`Selected appended FAT ramdisk:` lines). `uart.output` is the target's vUART,
i.e. the **Mu firmware console** — every UEFI/DXE/BDS line lives here and
*only* here: `BootRamdiskHelperDxe:`, `[Bds]Booting`, `[Bds] Expand`,
`FSOpen:`, `AppleANS ...`. The `logs/boot-*.log` file on disk contains the
launcher PTY stream only, so grepping it for BDS or Mu driver output always
returns nothing — which reads as "the event did not happen" rather than as an
error. For firmware-phase evidence use `abg events` / `events.jsonl` and match
on `kind`, not the boot log.

Note also that `FSOpen: Open 'segmono_boot.ttf'`/`'segoe_slboot.ttf'` and
`[Bds] Connect ConIn failed` are emitted by the Windows Boot Manager whichever
volume it booted from; they do **not** indicate which device was selected. Use
the expanded device path (`[Bds] Expand ...`) for that.
- State/logs: `~/Library/Application Support/AuroraDbg/`; bounded rotation.
- If the daemon starts while the target CDC pair is absent, it adopts the
  unique proxy/vUART pair as soon as it enumerates; no daemon restart or
  hard-coded USB serial identifier is required.
- `service stop` refuses while managed `run_guest` is live; closing its
  controller would strand a paused guest. Cleanly shut Windows down and wait
  for m1n1 recovery first.

## Boot

```text
abg boot profiles
abg boot validate [FEATURES] [--m1n1-artifacts DIR --mu-artifacts DIR]
abg boot prepare [FEATURES] [--m1n1-artifacts DIR --mu-artifacts DIR] [--jobs N] [--force-build]
abg boot start [FEATURES] [--m1n1-artifacts DIR --mu-artifacts DIR]
abg boot run [FEATURES] [--m1n1-artifacts DIR --mu-artifacts DIR] [--jobs N] [--force-build]
abg boot windows [FEATURES] [--m1n1-artifacts DIR --mu-artifacts DIR] [--jobs N] [--force-build] [--timeout SEC] [--stream]
abg boot status
abg boot wait [--timeout SEC]
abg boot tail [--lines N]
```

- Default: GPU + ANS + wireless + XHC2. GPU cannot be disabled.
- `FEATURES`: `--profile NAME`, `--no-ans`, `--no-wireless`, `--no-xhc2`, `--usb3-left`, `--no-usb3-right`.
- Exact artifacts are an atomic pair: specify both directories or neither. `validate`, `prepare`, `start`, `run`, and `windows` validate the pinned pair and never substitute a newer artifact.
- `--profile internal-storage` is the explicit ANS-in-Mu bring-up profile. It
  retains GPU and wireless while enabling ANS DXE, read-only Block I/O, and
  live OS handoff as one validated policy.
- `prepare`: reuse source-fingerprint-matched artifacts; build only changed/missing components. `--force-build`: rebuild Mu and m1n1.
- `start`: validate/launch existing artifacts. `run`: prepare then start.
- `windows`: prepare/start/report m1n1 -> Mu -> Windows -> agent ready. `--stream`: remain until exit/reset/fault.
- `--no-xhc2`: hide the right controller. `--usb3-left`: explicitly enable the full measured Asahi-style ATCPHY USB3 handoff for the left boot port. `--no-usb3-right`: keep XHC2 visible but leave its USB3 PHY off.
- Left-only USB3 uses `--no-xhc2 --usb3-left`; right-only USB3 uses the
  default profile without `--usb3-left`; `--usb3-left` with visible XHC2
  selects a distinct sealed dual-port profile. ABG never combines mismatched
  PIPE masks.
- Every armed direct-USB3 port must report one valid CD3217 STATUS +
  DATA_STATUS sample with plug present, Source/DFP, DATA_CONNECTION, and
  USB3_CONNECTION. USB4, Thunderbolt, DisplayPort, USB2-only, contradictory,
  or unreadable contracts fail before the PHY is armed. There is no direct
  USB3 fallback for a USB4 contract; that requires the ACIO/NHI router stack.
- Left-port acceptance requires m1n1 link-state/PHY success, Mu deferred PIPE completion for port 1, real Windows storage I/O, no xHCI/DWC3 fault, and clean SYSTEM_OFF.

Supervised left-port sequence:

```text
abg boot prepare --no-xhc2 --usb3-left
abg boot windows --no-xhc2 --usb3-left --timeout 900
abg windows debug xhci-left
abg windows debug uasp-module
abg windows shutdown
```

`prepare` must report both artifacts reused. Run `abg logs --stream` in a
second client when the complete m1n1/Mu/Windows trace is required.

## Mu

```text
abg mu profiles
abg mu doctor
abg mu build [--profile NAME] [--no-ans] [--no-wireless] [--no-xhc2] [--force-build]
```

Native macOS only; no backend selector. Matching sealed artifacts are reused;
`--force-build` is the only unconditional rebuild path. Build progress is live.
GPU remains on.

## m1n1

```text
abg m1n1 status|connect|disconnect|methods|doctor|artifact|chainload
abg m1n1 build [--jobs N] [--no-init] [--validate-only] [--force-build]
abg m1n1 read ADDRESS SIZE
abg m1n1 write ADDRESS HEX_BYTES
abg m1n1 eval 'PYTHON'
abg m1n1 call {iface|p|u} METHOD [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
```

- `methods`: callable names/signatures. `chainload`: verified latest artifact + reconnect.
- `build`: reuses a source-fingerprint-matched sealed artifact by default;
  `--force-build` rebuilds unconditionally. `--validate-only` validates without
  producing a new artifact.
- `write`: hex with optional spaces. `eval`: trusted local-development escape hatch.

## Hypervisor

```text
abg hv status|methods|break|continue|exit|reboot
abg hv stack [--frame FRAME]
abg hv state --all [--symbols|--no-symbols] [--max-frames N] [--timeout SEC]
abg hv eval 'PYTHON' [--timeout SEC]
abg hv call {iface|p|u|hv|fault|debug|storage|xfer} METHOD [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
abg hv gdb start [--socket PATH]
abg hv gdb stop
```

Calls execute on the managed HV thread, never by shell-text injection. Against
a running guest, `methods`, `call`, `eval`, `stack`, and GDB-control calls use
a temporary pause and resume exactly once. Only `hv break` intentionally leaves
the guest paused; a pre-existing fault pause is always preserved.
`storage` exposes the compact Windows boot-storage policy and loaded-module identity.

`hv state --all` captures every active guest CPU while preserving the existing
pause state. It temporarily pauses a running guest, switches through each
active CPU, records the full register context, exception state, DAIF masks,
and a bounded frame-pointer backtrace, then restores the originally selected
CPU. With `--symbols` (the default), guest PCs and backtrace addresses are
resolved through the running Windows kernel/module PDBs; `--no-symbols` keeps
the capture raw. The command is read-only and never resumes, reboots, or
recovers a pre-existing paused guest.

## Windows

```text
abg windows status|ping|agent|bluetooth|diagnostics|shutdown
abg windows agent-update [LOCAL]
abg windows run 'CMD.EXE COMMAND LINE'
abg windows ps [--slow] 'POWERSHELL'
abg windows push LOCAL REMOTE [--transport auto|proxy|serial]
abg windows pull REMOTE LOCAL [--transport auto|serial]
abg windows debug NAME [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
abg windows call METHOD [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
```

- Quote the complete guest command as one host argument.
- The guest channel admits one request at a time. Concurrent commands fail
  immediately with the active request ID instead of queueing. `RUN` and normal
  `PS` are guest-bounded; `ps --slow` selects the separately bounded long form.
  After an acknowledged timeout, ABG rejects new work until the late completion,
  probes with `PING`, and publishes `windows.recovered` when usable again.
- `ping` and `agent` are single short probes; they never inherit long command
  retry deadlines.
- `agent-update` syntax-checks the replacement, verifies its hash, atomically
  promotes it, restarts it under the rollback supervisor, and waits for the
  new READY event. `LOCAL` defaults to
  `AuroraSilicon/tools/serial/aurora-agent.ps1`. This is the supported agent
  deployment path; a plain file push never activates an agent.
- `windows status` exposes `active_request`, `blocked_request`, and
  `recovery_active`; no client-side sleeps or manual serial recovery are needed.
- `shutdown`: preferred Windows exit path. It streams submission, SYSTEM_OFF,
  recovery, and chainload progress. Success is returned only after resident
  m1n1 is recovered and the latest Aurora m1n1 is chainloaded. A bugcheck,
  exception, recovery failure, or chainload failure exits nonzero.
- Push `auto`: dpush/proxy -> serial. Pull `auto`: serial. Pull refuses overwrite.
  Serial push negotiates `PUT=2`: current agents replay identical lost chunks
  idempotently; older bounded agents use overwrite-safe small parts and an
  atomic verified join. ABG verifies the final SHA-256. Do not open a raw KD
  bridge or write bespoke transfer scripts for file deployment.
- Proxy push requires guest `INFO ... BOUNDED=1`; old inline agents are rejected before allocation. Upgrade with `abg windows agent-update`. Proxy allocation/save use bounded `PSL`, never unbounded `PS`.
- `snapshot` is always available without symbols. `bugcheck` reports the PSCI reset/x21 register-window hint as `suspected`; it does not claim to have read `KiBugCheckData`.
- Kernel diagnostics (`pnp`, `modules`, `processes`, `irq`, `irq-arbiter`, `aic-aliases`, `ans`, `wireless-dart`) break into m1n1, read the guest, and resume exactly once. They do not use PowerShell/WMI. A pre-existing fault remains paused.
- The managed reader catalog is shipped inside ABG. Diagnostics do not depend
  on an old driver checkout or any deleted `tools/m1n1-windows-debug.py`.
- `abg windows debug xhci-left` reports connected left-controller ports with decoded `high-speed-usb2`, `superspeed-usb3`, or `superspeed-plus` negotiation plus xHCI HSE and DWC3 bus-error state. `abg windows debug uasp-module` independently confirms whether `UASPStor.sys` loaded.
- `call`: raw managed `debug` scope.

## Windows KD

```text
abg windows kd start [--host HOST] [--port PORT]
abg windows kd status|stop
abg windows kd decode [CAPTURE]
```

Default `127.0.0.1:50000`. KD exclusively owns vUART until stopped. Raw traffic is captured.

## Headless WinDbg

For a full DbgEng session inside a Windows debugger VM, read
`docs/WINDBG.md`. The short form is:

```sh
abg windbg start --target qemu \
  --debugger-disk windows-debugger.qcow2 \
  --target-disk windows-target.qcow2 \
  --debugger-firmware edk2-aarch64-code.fd
abg windbg exec 'lm'
abg windbg events --wait 2
abg windbg stop
```

The debugger VM's Windows-side `aurora-windbg-agent.ps1` launches Microsoft's
headless `kd.exe`/DbgEng client. QEMU COM1 carries KD bytes; a separate local
TCP port carries JSON control messages by default (serial `COM2` is an
explicit alternative). The same debugger VM can attach to the physical Mac
target with `--target mac`.

## VDM

```text
abg vdm status
abg vdm probe
abg vdm reboot
```

`probe` is non-rebooting. `reboot` requests only a normal physical-target
reboot; explicit operator last resort only. ABG never asks VDM for serial,
debug-USB, DFU, or Recovery Mode. Installed m1n1/m1n2 owns serial startup.
Agents never call `vdmctl` or invoke VDM recovery themselves. Managed boot
recovery owns proxy retry, fixed-command VDM fallback, event-driven
reconnection, and m1n1 chainload.
The explicit `abg vdm` commands are operator diagnostics only.

Managed boot's integrated first fallback may use the internal
`recover-reboot` command. It still requests only a normal target reboot; when
the local HPM controller is inherited wedged in DBMa, it permits at most one
local controller reset before retrying. It never selects serial, debug-USB,
DFU, or Recovery Mode. The second bounded fallback and the legacy migration
backend use plain `reboot`. All helper and reconnect waits are polled in
five-second-or-shorter slices.

## Agent patterns

```sh
abg --compact status
abg boot windows --timeout 900
abg boot windows --stream
abg logs --lines 200
abg logs --stream
abg events --after "$last_id" --follow --timeout 30
abg windows debug pnp '"PCI|USB|ACPI"' 500
```
