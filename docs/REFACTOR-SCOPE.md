# Refactor scope: drivers repo

This branch is a placeholder with a survey. The work has not started, because
m1n1 and mu come first and the answers there change what belongs here.

What follows is measured, not estimated.

## Shape

1,015,127 tracked lines. 48 drivers. The two GPU drivers are 168,212 of them.

| Area | Lines | Note |
| --- | --- | --- |
| `drivers/AppleAgxGpu` | 89,040 | |
| `drivers/AppleAgxWddm` | 79,172 | |
| `drivers/AppleBcmWifi` | 47,624 | |
| `drivers/AppleBcmBluetooth` | 22,853 | |
| `drivers/AppleDisplay` | 19,641 | |
| 43 more drivers | | |
| `tests/` | 16,611 | see below |
| `auroradbg/` | 25,146 | the toolchain, and it earns its size |
| `tools/` | | 37 entries, 11 of them WinPE build scripts |
| markdown | 11,790 across 84 files | |

## What the m1n1 and mu passes found, and whether it is here too

**Source-substring tests. Yes, and worse.** 56 of the 64 Python tests in
`tests/` read a file and assert it still contains particular strings. In m1n1
that was 11 of 22 and in mu 10 of 16. Here it is the overwhelming majority of
16,611 lines. In mu, four such tests were already failing on `main` and nobody
had noticed, because a test that can only fail when the code is edited stops
being read.

This is the single biggest item and it needs the same treatment: keep the ones
that compile real code and run it, delete the ones that grep.

**Copy-pasted build scripts. Fixed.** `tools/` had 11 `build-j414s-*-winpe.sh`
totalling 1,927 lines that had drifted rather than merely been copied, and 14
`make-*-catalog-qemu.sh`. They are now `tools/winpe.py` with recipes in
`tools/winpe/*.json`, and `tools/catalog.py` with a table in
`tools/catalog/drivers.json`. Neither names a machine: `--device` selects the
integration directory, so the same recipe builds for another Mac.

**Machine-specific constants in machine-agnostic code.** Not yet measured here.
It is what `AcpiPlatform.c` had in mu, 82 hardcoded J414s MMIO literals in the
SoC-agnostic package, and the driver equivalent is worth checking before adding
a second machine.

## What has to be decided before this pass, not during

**Which drivers are real.** 48 driver directories, and the project has proven
boot, storage, display, input, network and software rendering. That does not
mean 48 shipping drivers. Each one needs a state: shipping, in progress, or
abandoned. The abandoned ones should go, and their findings should end up in a
doc the way m1n1's media census did.

**What m1n1 stops doing.** `docs/FORK.md` in m1n1 says a handoff belongs in the
bootloader only if the window it closes opens before any Windows driver can run.
Two things pass that test on J414s. Everything else there is debt owed to a
driver here, and the list of what comes back is an input to this pass.

**What the installer needs.** The installer has to place drivers where Windows
Setup finds them. That is a packaging contract this repo does not have yet, and
designing the refactor without it means designing it twice.

## Not in scope

`auroradbg`. It is 25,146 lines and it is the reason any of this is debuggable.
It should *grow*: the image-sealing tools removed from m1n1 and flagged in mu
belong here, and moving mu's needs a matching change to
`src/auroradbg/target.py`, which reads the tool and build-script paths from
target config.
