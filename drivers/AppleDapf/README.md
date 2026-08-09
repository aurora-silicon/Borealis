# Apple DAPF driver

Portable codecs and a fail-closed KMDF scaffold for Apple's DART Aperture
Filter (`ACPI\NTAS0061`). DAPF controls DMA-adjacent security policy, so the
driver deliberately performs no hardware writes until complete platform data
is available.

## Status

- T8020, T6000, and T8110 record layouts and register planning are
  host-tested.
- ACPI generation identity, config records, resource association, and PMGR
  sequencing are not yet defined for the Windows platform contract.
- `AppleDapfProgramEntries()` returns `STATUS_NOT_IMPLEMENTED`; unknown
  generation or incomplete data never falls back to guessed constants.

## Layout

- `AppleDapfCore.c`, `.h`: portable record parsing, validation, and register
  plans.
- `AppleDapf.c`, `.h`: KMDF resource boundary and disabled hardware path.
- `AppleDapf.inx`, `.vcxproj`, `Build-Arm64.ps1`: Windows package scaffold.
- `tests/`: strict-warning and sanitizer host coverage.

Platform support must supply the associated DART instance, DAPF generation,
config-record data, and power-domain ownership before programming can be
enabled.

## Build and test

```sh
drivers/AppleDapf/tests/run-host-tests.sh
powershell -ExecutionPolicy Bypass -File drivers/AppleDapf/Build-Arm64.ps1
```

The portable implementation is MIT-derived from m1n1.
