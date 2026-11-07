# J813 command-state mapping correction

The original Windows table treated the first PMGR SRAM frequency as state 1.
That was incorrect: state 1 is a 300 MHz floor, and the SRAM entries start at
state 2. The public J813 Linux qualification timed a dependent decrement loop
against CNTPCT_EL0 and established the bounded E states 1–2 and P states 1–10.
See the pinned source URLs and hashes in the validation JSON and E2E fixture.

The November 6 Windows E2 → E1 → E2 fixed-work run reproduced a roughly 3.2–3.7x
slowdown and restored throughput. That supports the corrected 972/300 ratio;
it is not an independent Windows clock measurement. Command-state readback
continues to mean a request, not achieved frequency or freedom from throttling.

## Failure model, recorded before the correction

- Treating an SRAM array index as a hardware state mislabels E2 and P10 and
  omits the special 300 MHz floor. An independently sourced ladder must drive
  the production lifecycle/client replay, not expectations copied from C.
- Publishing all SRAM entries admits unqualified states or encourages later
  policy code to do so. Expose only E1–2/P1–10; reject every other state before
  reading or writing MMIO. Reject an unqualified boot state without writes.
- A frequency-sorted table or shifted bound can select the wrong hardware
  command. Exercise every admitted state through the real IOCTL dispatcher and
  native client, check the emitted low five bits, preserved register bits,
  commanded label, and unchanged other cluster, then restore the boot state.
- A lower boot level must lower the ceiling. Iterate every qualified boot
  state and prove requests above that admitted state produce no write.
- A stale client or driver can interpret an old table as the corrected one.
  Keep ABI structure sizes stable, but require corrected 2/10 counts in the
  client. Replay an old 8/19-count response and require no SET IOCTL.
- Query, startup, rejection, teardown, and output errors must remain write-free;
  preserve existing timeout/quarantine and resource-admission scenarios.
- An offline replay does not prove a new Windows binary loads. Produce a full
  ARM64 driver/client build, source hashes and PE gates; root performs the
  separate native Windows installation/query/transition checks.

## Reproduction

Run `python3 tests/e2e/cpufreq-driver.py --out <new-output-directory>`. The runner
checks the pinned public DTS bytes and extracts its explicit `opp-level`/
`opp-hz` pairs. The real driver and client are replayed with traced OS/MMIO
services under ASan/UBSan. The receipt binds inputs, trace, executable, and the
derived ladder. The frozen pre-correction run must fail the corrected query
expectation before a SET; the corrected run must pass the complete lifecycle.

The package version is 0.2.0.2. E2 remains the maximum admitted E command and
P10 the maximum P command; their labels are now 972 MHz and 3516 MHz. No
automatic governor, PEP registration, or new hardware access is added.
