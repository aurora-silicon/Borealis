# abg

`abg` is Aurora Silicon's CLI for the single-owner auroradbg background
service used for Apple Silicon Windows bring-up. It unifies:

- every m1n1 proxy, utility, and hypervisor callable;
- controlled m1n1 hypervisor breaks and Windows kernel diagnostics;
- the Windows serial agent, PowerShell/cmd execution, and verified file copy;
- Mu profile discovery, native macOS builds, validation, and selection;
- m1n1 → Mu → Windows boot supervision and outcome classification;
- safe, fixed-command `macvdmtool` recovery; and
- exclusive raw serial bridging for Windows KD.

The daemon owns connections. CLI processes never open a USB serial device.
If a legacy `run_guest.py`, `ntasid.py`, or UART logger already owns an
endpoint, abg reports that owner and does not probe around it.

## Development setup

Use a Python that can already import the m1n1 proxy dependencies:

```sh
cd /path/to/AuroraSilicon-workspace
./auroradbg/Tools/bootstrap.sh
./auroradbg/.venv/bin/abg status
```

The first CLI request starts the user daemon automatically. `abg service
stop` asks it to drain and exit. Configuration defaults to sibling `m1n1` and
`mu` repositories plus the workspace's `AuroraSilicon` main repository. The
unique CDC interface-1/interface-3 pair is discovered automatically. Override
ambiguous paths in
`~/.config/auroradbg/config.toml`:

```toml
[auroradbg]
workspace = "/path/to/AuroraSilicon-workspace"
proxy_device = "/dev/cu.usbmodem<target-interface-1>"
vuart_device = "/dev/cu.usbmodem<target-interface-3>"
```

The default target is `j414s`. For the experimental M5 MacBook Air path, set
`target = "j813"` in the same table (or export `AURORADBG_TARGET=j813`). That
target deliberately selects the sibling `m1n1-windows` checkout and the
`uefi-shell-aic` Mu profile; it does not enable the WinPE/Windows lane yet.

For login-start and crash restart, install the generated per-user LaunchAgent:

```sh
abg service install
abg service installed
```

All commands return JSON. That is intentional: the CLI is designed to be
predictable for both people and coding agents.

## Core commands

```sh
abg status
abg service methods
abg events --follow --timeout 60

# Discover and invoke the complete direct m1n1 API.
abg m1n1 methods
abg m1n1 call p read32 0x23b100000
abg m1n1 read 0x800000000 0x100
abg m1n1 eval 'u.adt["chosen"]'
abg m1n1 chainload # verified Aurora artifact, then reconnect

# A managed live guest: these trigger a controlled break and run on the HV thread.
abg hv status
abg hv stack
abg windows diagnostics
abg windows debug bugcheck
abg windows debug snapshot --kw stack_bytes=4096
abg windows debug pnp '"PCI|USB"' 100
abg windows call win_msi
abg hv continue

# Windows agent channel.
abg windows ping
abg windows agent
abg windows bluetooth # read-only PnP/BTHX/services/registry/event snapshot
abg windows ps 'pnputil /enum-devices /class Net'
abg windows run 'whoami /all'
abg windows push build/AppleFoo.sys 'C:\AuroraSilicon\drivers\AppleFoo.sys'
abg windows push build/AppleFoo.sys 'C:\AuroraSilicon\drivers\AppleFoo.sys' --transport proxy
abg windows pull 'C:\Windows\MEMORY.DMP' ./evidence/MEMORY.DMP
abg windows shutdown # streams /s /f -> SYSTEM_OFF -> recovery -> m1n1 chainload

# Firmware and boot.
abg mu doctor
abg mu profiles
abg mu build
abg mu build --no-ans
abg mu build --no-wireless
abg mu build --no-ans --no-wireless
abg mu build --no-xhc2
abg m1n1 doctor
abg m1n1 build
abg boot prepare
abg boot prepare --force-build # explicitly rebuild both firmware components
abg boot validate
abg boot start
abg boot windows # prepare, launch, stream state, exit on Windows or a real fault
abg boot windows --no-xhc2 --usb3-left # left USB3 boot; right controller hidden
abg boot status
abg boot tail

# Experimental MacBook Air M5: build and validate the UEFI-shell pair only.
AURORADBG_TARGET=j813 abg m1n1 build
AURORADBG_TARGET=j813 abg mu build --profile uefi-shell-aic
AURORADBG_TARGET=j813 abg boot validate --profile uefi-shell-aic

# Recovery is explicit because it immediately resets the attached target.
abg vdm probe
abg vdm reboot
```

`abg boot start` always asks the existing artifact validator to run
first, passes `--no-uart-log`, and keeps the launcher's PTY alive. The daemon
drains the secondary UART continuously, so Mu output and the later Windows
agent share one owner without the old handoff race. Managed boots enable the
programmatic dpush reader used by the proxy transfer lane.

`ans-gpu-wireless` is the implicit safe profile. ANS, wireless, and the
right-side XHC2 controller are removed individually with `--no-ans`,
`--no-wireless`, and `--no-xhc2`; every selectable combination keeps GPU
enabled because a GPU-free firmware image does not boot safely.

`boot windows` is the agent-facing end-to-end command. The daemon suspends its
direct proxy owner during the chainload, keeps the run_guest PTY, m1n1 control
socket, and vUART active together, and returns success only after the Windows
agent announces readiness. `events --follow` uses service long-polling rather
than shell polling. Events and full boot output are retained under
`~/Library/Application Support/AuroraDbg/logs` with bounded rotation.

When USB3 is armed, the preload reads CD3217 STATUS and DATA_STATUS as one
read-only sample. It proceeds only for a plain direct-USB3 Source/DFP
contract. USB4, Thunderbolt, DisplayPort, USB2-only, disconnected, and
unreadable states fail before ATCPHY programming; USB4 requires the separate
ACIO/NHI host-router path and is never treated as direct DWC3 USB3.

After `windows shutdown`, a managed `PSCI SYSTEM HOLD` is classified as
`SYSTEM_OFF`, the guest is rebooted immediately, and the verified latest
Aurora m1n1 artifact is RAM-chainloaded automatically once resident m1n1
reappears. The command succeeds only after that chainload completes; a fault,
recovery failure, or chainload failure exits nonzero. If an idle resident proxy
has already failed its bootstrap protocol,
`boot windows` invokes ABG's fixed-command VDM recovery internally, waits for
the m1n1 connection event, and only then starts the chainload. Agents never run
`vdmctl` or `macvdmtool`.

`boot prepare` is the target-free path for a clean workstation. It fingerprints
the complete Mu and m1n1 source states (commits, submodules, staged, modified,
and untracked files), reuses matching sealed artifacts, builds only changed or
missing components, verifies both artifact sets, and stops before touching
hardware. `boot run` and `boot windows` use the same cache. Pass
`--force-build` to any of those commands to rebuild both components explicitly.
When a rebuild is needed, Mu seeds the new commit-scoped output with the latest
profile compiler state and m1n1 uses a shared incremental `make` work tree.
`boot start` remains the explicit existing-artifacts path.

File transfer selection is explicit and observable in the JSON result:

- `proxy` is the old dpush design: it pins a Windows buffer and calls
  `win_push()` through the managed
  hypervisor API. It never signals a process or types into the m1n1 shell.
- `serial` is the reliable CRC-framed compatibility path.
- `auto` chooses the managed proxy path for pushes, then serial. Pulls use the
  verified serial lane.

Host pulls use exclusive creation and refuse to overwrite evidence. An
incomplete pull never replaces its destination.
Serial retries reuse a request identity, and the v2 Windows agent keeps a
bounded reply cache, so a lost response does not execute `RUN` or PowerShell a
second time. Each agent start also synchronizes the guest clock to the host so
SetupAPI, event-log, and boot timestamps can be correlated directly.

## Debugger modes

The managed run_guest preload installs an RPC adapter into its real `HV`
instance. Calls are queued from a Unix-socket thread, the guest is interrupted
through m1n1's supported `HV.interrupt()`, and the operation executes on the
hypervisor thread while paused. No command text is stuffed into a REPL.

Two debugger transports are available:

- `abg hv gdb start` exposes m1n1's EL1/EL2 GDB server.
- `abg windows kd start --port 50000` changes the vUART into an exclusive
  transparent loopback TCP bridge for a Windows serial KD session. Stop it to
  return the port to the framed Windows agent. Every target byte is preserved
  in a timestamped binary capture, which can be decoded with `abg windows
  kd decode [capture]` using the repository's verified KD packet decoder. KD
  and the agent cannot share a byte stream and abg refuses to pretend
  otherwise. Active ACK/break-in behavior remains experimental until its
  documented protocol assumptions are verified on this target.
- `abg windbg start` runs Microsoft's headless `kd.exe`/DbgEng client inside a
  separate Windows QEMU VM. COM1 is the raw KD stream; COM2 is a separate JSON
  control socket. Use `--target qemu` for a second Windows VM or `--target mac`
  for the physical Mac vUART. The simple setup and command examples are in
  [docs/WINDBG.md](docs/WINDBG.md).

## Native Mu builds

`abg mu doctor` checks the exact CLANGPDB toolchain, recursive submodule
state, host architecture, and isolated native virtual environment. Mu builds
are always native; there is no backend selector in the public CLI. The native
frontend is [build-j414s-windows-native.sh](../mu/Tools/build-j414s-windows-native.sh):
it uses Stuart directly on Apple Silicon, keeps `Build` and `Conf` under the
profile output identity, and seals the same reproducible manifest contract.

On this workstation the native path has been exercised end to end: it builds
Darwin/ARM BaseTools from the pinned Mu source in an output-local directory,
builds the `ans-gpu-wireless` firmware with CLANGPDB, passes all 94 PE/COFF
image validations, and seals a verified manifest with a native toolchain
identity. The default boot profile has been exercised on J414s hardware. A
shutdown/recovery run reached an OS-originated PSCI `SYSTEM_OFF` boundary and
automatically returned to the latest chainloaded m1n1; visible graceful
shutdown through the accepted `/s /f` command remains to be verified visibly.

See [REFERENCE.md](docs/REFERENCE.md) for the dense agent-facing command contract
and [architecture.md](docs/architecture.md) for state and safety rules.

## VDM helper

The privileged helper is now part of this repository. It accepts only `nop`,
`reboot`; it never selects serial, debug-USB, DFU, or Recovery Mode and never runs a shell or an
operator-supplied path. Building is unprivileged, while installation is the
one intentional privileged step:

```sh
make -C native/vdm
sudo make -C native/vdm install
abg vdm probe
```

Until the integrated helper is installed, ABG can use an already-installed
legacy normal-reboot service through its internal compatibility client. The
same `nop`/plain-`reboot` allowlist applies and the ABG CLI remains the only
recovery interface.

## Verification policy

Unit and native-helper build tests are fully offline. Hardware actions are
never part of the test suite. A live boot, proxy probe, VDM request, Windows
command, or file transfer happens only after its corresponding CLI command is
explicitly issued.
