# abg

`abg` is Aurora's single-owner build, boot, debug, recovery, and Windows guest
control service. The daemon owns serial endpoints; CLI processes communicate
over its Unix socket and never probe around another owner.

## Setup

```sh
cd /path/to/AuroraSilicon-workspace
./AuroraSilicon/auroradbg/Tools/bootstrap.sh
printf 'AURORADBG_TARGET=j414s\n' >> .env
./AuroraSilicon/auroradbg/.venv/bin/abg status
```

The ignored workspace `.env` is suitable for a local target default. Without
`AURORADBG_TARGET`, a target argument, or `target` in config TOML, `abg`
refuses to start. Board selection is never inferred.

Optional overrides live in `~/.config/auroradbg/config.toml`:

```toml
[auroradbg]
workspace = "/path/to/AuroraSilicon-workspace"
target = "j414s"
proxy_device = "/dev/cu.usbmodem<interface-1>"
vuart_device = "/dev/cu.usbmodem<interface-3>"
```

The first request starts the user daemon. `abg service stop` drains and exits;
`abg service install` installs the per-user LaunchAgent.

## Common commands

```sh
abg status
abg events --follow --timeout 60

abg m1n1 methods
abg m1n1 call p read32 0x23b100000
abg m1n1 doctor
abg m1n1 build

abg mu doctor
abg mu profiles
abg mu build

abg boot prepare
abg boot validate
abg boot windows
abg boot status
abg boot tail

abg hv status
abg hv stack
abg windows diagnostics
abg windows ping
abg windows run 'whoami /all'
abg windows push local.bin 'C:\AuroraSilicon\local.bin'
abg windows pull 'C:\Windows\MEMORY.DMP' ./evidence/MEMORY.DMP
abg windows shutdown

abg vdm probe
abg vdm reboot
```

All commands return JSON. The dense command contract is in
`docs/REFERENCE.md`.

## Build and boot model

`boot prepare` fingerprints all three source trees, reuses matching sealed
artifacts, and builds only changed or missing m1n1/Mu components. It does not
touch hardware. `--force-build` explicitly discards the cache decision.

The selected `targets/<target>/target.json` supplies builder paths, artifact
roots, default Mu profile, USB/MMIO topology, and boot runner. Generic builders
receive the target explicitly and seal it into their manifests. Legacy J414s
script and manifest names remain readable during migration.

`boot windows` prepares, launches, streams state, and succeeds only after the
Windows agent announces readiness. The daemon keeps the run_guest PTY, m1n1
control socket, and vUART under one owner. Events and boot logs are retained
under `~/Library/Application Support/AuroraDbg/logs` with bounded rotation.

The current J414s default Mu profile is `internal-storage`. Feature flags select
explicit sealed profiles; every safe profile retains the mandatory GPU resource
contract.

## USB safety

Direct USB3 and routed USB4 are different transports and different PIPE mux
values. They cannot own the same port in one run.

Before arming direct USB3, the preload measures CD3217 STATUS/DATA_STATUS and
requires an attached Source/DFP USB3 contract. USB4, Thunderbolt, DisplayPort,
USB2-only, disconnected, and unreadable links fail before PHY programming.
USB port numbers, Windows aliases, and router adapters come from target data.

The bounded USB4 ladder never commits the PIPE mux. An in-boot commit is a
separate explicit opt-in and must match a Mu artifact sealed to preserve that
routed port.

## Windows and debugger transports

- `auto` uses the managed proxy lane for pushes, then serial; pulls use serial.
- `serial` is CRC-framed and retries by request identity.
- `proxy` uses the managed hypervisor transfer path.
- Host pulls use exclusive creation and never overwrite evidence.

Managed hypervisor calls interrupt through m1n1's supported API and execute on
the paused HV thread. No command text is injected into a REPL.

Debugger options:

- `abg hv gdb start` — m1n1 EL1/EL2 GDB server
- `abg windows kd start --port 50000` — exclusive raw vUART KD bridge
- `abg windbg start` — headless DbgEng client in the debugger VM

KD and the framed Windows agent cannot share a byte stream; `abg` enforces
exclusive ownership.

## Recovery

VDM recovery is intentionally explicit because it resets hardware. The
privileged helper accepts only `nop` and normal `reboot`; it never runs a shell
or accepts a caller-supplied executable path.

```sh
make -C native/vdm
sudo make -C native/vdm install
```

Managed Windows shutdown waits for an OS-originated PSCI boundary, performs
recovery, and chainloads the latest verified m1n1 artifact. A fault or failed
recovery remains a nonzero outcome.

## Verification policy

Unit and native-helper tests are offline. A boot, proxy probe, Windows command,
file transfer, or VDM action occurs only after the matching CLI command is
explicitly issued. See `docs/architecture.md` for ownership and state rules.
