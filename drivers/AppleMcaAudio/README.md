# Apple MCA audio driver

ARM64 KMDF/ACX driver for the Apple MCA audio complex (`ACPI\NTAS0080`). It
brings up clocks, MCA/ADMAC, the CS42L84 headset codec, and six TAS2764-class
speaker amplifiers. The Windows endpoint is capture-only.

> **Do not test this driver by playing audio through the internal speakers.**
> There is no supported render path, and incorrect amplifier programming can
> permanently damage the speakers.

## Status

- Headset microphone: ACX capture endpoint, mono, 24 valid bits in 32-bit
  containers, with the target-supported sample rates.
- Speaker I/V sense: capture-only path feeding the thermal supervisor.
- Speaker and headphone render: deliberately unavailable.
- Interrupts: not used; the target's relevant AIC lines exceed the Windows GIC
  carrier range, so capture and jack detection use bounded polling.
- Portable register, clock, DMA, codec, and safety logic is host-tested.

## Safety invariants

The driver fails closed and preserves these invariants:

- Amplifiers remain shut down and clamped unless every safety gate is open.
- DVC never goes below the compiled attenuation floor and amplifier gain never
  exceeds the compiled ceiling.
- Safety clamps are the first writes after amplifier reset.
- Every amplifier/codec script is audited before it reaches I2C.
- No memory-to-device ADMAC channel or transmit SERDES is started.
- The SIO DART translates only the capture arena; bypass is not a fallback.
- Read-back mismatch drops the amplifier enable supply.
- The public IOCTL surface is read-only.

The thermal supervisor requires complete I/V blocks and a continuously renewed
lease. A missed lease re-clamps the amplifiers. Arming proves the capture and
model path ran; it does not by itself authorize render or prove that powered
sense signals are valid.

## Architecture

- `AppleMcaAudio.c`, `.h`, `.inx`: KMDF/ACX resources, endpoint, and telemetry.
- `AppleMcaHw.c`, `AppleMcaMca.c`: power, pinctrl, clocks, I2C, and MCA setup.
- `AppleMcaDma.c`, `AppleMcaDmaCore.c`: DART domain and capture rings.
- `AppleMcaSense.c`, `AppleMcaSpeakerSafety.c`: I/V capture and watchdog.
- `AppleMcaAmp.c`, `AppleTas2764Core.c`: amplifier sequencing and clamps.
- `AppleMcaJack.c`, `AppleCs42l84Core.c`: headset codec and capture path.
- `AppleSpeakerSafetyCore.c`: portable voice-coil thermal model.
- `AppleMcaCaptureCore.c`, `AppleAdmacCore.c`, `AppleNcoCore.c`: portable
  stream, DMA, and clock planning.
- `tests/`: host tests plus optional target-ADT contract checks.

ACPI resource ordering is a strict ABI. The driver accepts only the complete
supported resource layouts and refuses partial optional groups so a shifted
window cannot be programmed as another device.

## Diagnostics

The driver exposes read-only telemetry for power/clock state, amplifier faults
and temperatures, compiled safety limits, DART adoption, capture progress,
codec identity, jack state, and ACX publication. These interfaces diagnose
bring-up without enabling output.

## Build and test

```sh
drivers/AppleMcaAudio/tests/run-host-tests.sh
drivers/AppleMcaAudio/build-macos.sh
tools/driver package mca-audio
```

Packaging runs the safety tests before signing or staging the driver.
