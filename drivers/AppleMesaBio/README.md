# Apple Touch ID biometric driver

Windows Biometric Framework driver and adapter set for Apple Touch ID. The
kernel package has a hardware-independent stub backend for WBDI bring-up and a
SEP-backed backend that compiles the vendored `touchid/` protocol core.

## Status

- WBDI structures, capture-result codec, template index, enrollment state,
  presence/wake behavior, deletion policy, and stub backend are host-tested.
- Both ARM64 kernel backends compile and link at `/W4 /WX`.
- No SEP or sensor hardware path has run under Windows.
- The user-mode biometric adapters require a Windows user-mode CRT that is not
  present in the macOS cross-build workspace; their ABI is checked against the
  SDK independently.

## Security model

Template and identity operations are enclave-first, index-second. A failed
enclave operation never produces a successful match or removes only the local
record. Presence indicates a touch, never an authentication result. Wake is
advertised only when the active backend supports presence callbacks.

The simulated-finger control surface is privileged and is refused by the SEP
backend. It exists only to exercise WBDI match, retry, lockout, enrollment, and
wake flows before hardware is available.

## Hardware gates

- `dart-sep` must provide a verified mapping policy for every SEP/SBIO buffer.
  Identity mapping is opt-in only when the boot chain is known to leave the
  stream in bypass.
- Enroll and match require the SEP-driven SIO/SPI sensor path; they are not
  ordinary SBIO mailbox operations.
- Match-result payload offsets require a traced enrollment/match and are not
  guessed.
- The SEP mailbox interrupt and Mesa GPIO power path still need verified
  platform routing/ownership.
- Enhanced Sign-in Security requires a Microsoft-signed VTL1 secure-device
  package and is outside the current driver.

## Layout

- `AppleMesaBio.c`, `.h`, `.inx`: WBDI/KMDF package and request dispatch.
- `AppleMesaBioCore.c`, `.h`: portable capture, identity, index, and enrollment
  state.
- `AppleMesaBioStub.c`: hardware-independent backend.
- `AppleMesaBioSep.c`, `AppleMesaBioPlat.c`: SEP/SBIO and platform glue.
- `AppleMesaBioWbdi.h`: pinned WBDI ABI.
- `adapters/`: sensor, engine, and storage adapter sources.
- `tests/`: portable behavior and SDK ABI checks.

## Build and test

```sh
drivers/AppleMesaBio/tests/run-host-tests.sh
drivers/AppleMesaBio/build-macos.sh
```

Root-enumerated stub testing must never be confused with hardware or biometric
security qualification.
