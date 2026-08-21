# Apple MCA audio driver

ARM64 KMDF/ACX driver for the Apple MCA audio complex (`ACPI\NTAS0080`). It
brings up clocks, MCA/ADMAC, the CS42L84 headset codec, and six TAS2764-class
speaker amplifiers, and publishes a headset microphone capture endpoint and an
internal speaker render endpoint.

> **This build cannot make a sound, and that is not a configuration.** It is
> compiled at bring-up phase 1: the write that connects the transmit SERDES to
> the amplifier pins is not in the binary. See "The two phases" below.
>
> Do not attempt to work around it by playing audio through the internal
> speakers. Incorrect amplifier programming can permanently damage them.

## Status

- Headset microphone: ACX capture endpoint, mono, 24 valid bits in 32-bit
  containers, with the target-supported sample rates.
- Speaker I/V sense: capture-only path feeding the thermal supervisor.
- Speaker render: ACX render endpoint, stereo, 48 kHz, 24 valid bits in 32-bit
  containers, mapped onto six amplifier slots. Published only when both opt-ins
  are present; inaudible in every shipped build.
- Amplifier power: the six parts can now leave `SHUTDOWN` for `MUTE` with I/V
  sense powered up. That step makes no sound and it is what gives the thermal
  model measurements instead of zeros.
- Interrupts: not used; the target's relevant AIC lines exceed the Windows GIC
  carrier range, so capture, render and jack detection use bounded polling.
- Portable register, clock, DMA, codec, render and safety logic is host-tested.
- None of it has executed on the target.

## The two phases

Speaker bring-up happens in two phases and the phase is compiled in
(`NTASI_MCA_RENDER_PHASE`), not configured.

**Phase 1 — power up and render, play nothing.** Everything runs: the client's
audio is mixed onto the six amplifier slots, written into the DMA ring, and
consumed by the transmit SERDES. Periods complete, and the thermal supervisor
models real power from real I/V sense. `PORT_ENABLES_TX_DATA` is never set and
the amplifiers stay in `MUTE`, so no current reaches a voice coil. What the
driver would have sent is read back with `IOCTL_NTASI_MCA_GET_RENDER_SNAPSHOT`
and checked with `tools/decode-apple-mca-render-snapshot.py`:

```sh
decode-apple-mca-render-snapshot.py snapshot.bin --expect left
```

A left-only stimulus must drive slots 0, 2 and 4 and leave 1, 3 and 5 at
exactly zero. That one reading settles the channel order, the stereo mapping
and the container packing together.

**Phase 2 — play on the speakers.** Only after phase 1 has passed. Moving to it
adds the port connect and the amplifier `ACTIVE` transition to the binary, and
is a deliberate, separately reviewable edit. See `SPEAKER_SAFETY.md` section 7.

### Running phase 1

The dry run still needs both opt-ins, because it is the same code path and the
same endpoint. In phase 1 they mean "exercise the render path", not "let me
hear it": with `NTASI_MCA_RENDER_PHASE` at `DRY_RUN` there is no code in the
binary that could make either of them audible.

Expect the speakers to become the default playback device the moment the
endpoint appears, and expect everything on the machine to play into it
silently. That is the point — audio has to be flowing for there to be anything
to verify — but it does mean a machine left in phase 1 with the opt-ins set
looks exactly like a machine whose audio is broken. `IOCTL_NTASI_MCA_GET_
RENDER_SNAPSHOT` is how you tell the difference: a non-zero `FramesWritten`
says the driver is receiving and mapping audio it is deliberately not
playing.

## The four gates

The phase decides what the binary can do. These four decide whether it does,
and they are independent by construction:

1. **The ACPI opt-in.** `ntasp,mca-allow-render` in this device's `_DSD`, read
   through the tree's one ACPI package walker. Absent, malformed, unanswered,
   or any value other than 1 all mean no.
2. **The registry opt-in.** `AllowSpeakerRender = 1` under the service key. The
   INF writes 0.
3. **The authorisation token.** Minted per period from the thermal supervisor's
   own verdict and expiring after 100 ms, which is shorter than the supervisor's
   250 ms lease, so a token cannot outlive the lease that justified it. Every
   plan builder that could open the pin path refuses without a live one; the
   builders that close it take none.
4. **`NTASI_SPKSAFE_OUTPUT_AUTHORISED`**, compiled in as 0. While it is 0 the
   supervisor pins every amplifier's DVC at the locked value, about -100 dB,
   regardless of what any caller asks for. Nothing in the driver reads it,
   tests it or can work around it: it takes effect inside the supervisor,
   below every path that could ask for output.

Gates 1-3 are runtime decisions. Gate 4 is a deliberate, separately reviewable
edit, and it is a *different* edit from moving to phase 2: phase 2 connects the
pins, gate 4 unpins the volume. Reviewing either should not silently approve
the other.

## Safety invariants

The driver fails closed and preserves these invariants:

- Amplifiers remain shut down and clamped unless every safety gate is open.
- DVC never goes below the compiled attenuation floor and amplifier gain never
  exceeds the compiled ceiling.
- Safety clamps are the first writes after amplifier reset.
- Every amplifier/codec script is audited before it reaches I2C.
- No memory-to-device ADMAC channel or transmit SERDES is started without a
  live authorisation token; the calls that stop them require none.
- `PORT_ENABLES_TX_DATA`, the bit that connects the SERDES to the pins, is
  emitted from exactly one function in the tree.
- The SIO DART translates only the driver's own arena; bypass is not a
  fallback.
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
- `AppleMcaRenderCore.c`: the authorisation token, the TX register plans, and
  the stereo-to-six-amplifier mapping.
- `AppleMcaRender.c`, `AppleMcaAcxRender.c`: the render orchestration and the
  ACX render circuit.
- `AppleMcaCaptureCore.c`, `AppleAdmacCore.c`, `AppleNcoCore.c`: portable
  stream, DMA, and clock planning.
- `tests/`: host tests plus optional target-ADT contract checks.

ACPI resource ordering is a strict ABI. The driver accepts only the complete
supported resource layouts and refuses partial optional groups so a shifted
window cannot be programmed as another device.

## Diagnostics

The driver exposes read-only telemetry for power/clock state, amplifier faults
and temperatures, compiled safety limits, DART adoption, capture progress,
render progress and refusals, codec identity, jack state, and ACX publication. These interfaces diagnose
bring-up without enabling output.

## Build and test

```sh
drivers/AppleMcaAudio/tests/run-host-tests.sh
drivers/AppleMcaAudio/build-macos.sh
tools/driver package mca-audio
```

Packaging runs the safety tests before signing or staging the driver.
