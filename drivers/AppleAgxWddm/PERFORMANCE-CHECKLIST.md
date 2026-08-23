# GPU performance checklist

This is the measured optimization queue for the Apple M2 Pro WDDM stack. A
box is checked only after the implementation has passed its stated gate.
Hardware-negative changes stay recorded in `HARDWARE-ITERATIONS.md` and do not
become performance claims.

## Current measured budget

The latest healthy 26.616-second 60 Hz desktop capture recorded 570 submits,
568 final synchronizations and 375 completed presents. Final synchronization
cost 7.055 ms per submit and consumed 95.82 GiB of cache publication, or 3.60
GiB/s. Each displayed frame caused 1.52 submits and about 262 MiB of CPU cache
cleaning. The direct publisher cleaned 11,061 unique native pages per submit;
697 more candidates were duplicates. Submit cost, not the display transaction
path, remains the dominant frame-rate limiter.

Completion work is the second proven CPU sink: one 45-second capture recorded
17,744 completion-side `DeviceLock` acquisitions, 6,818 scheduler DPC entries
and 7,931 DPC requests. Conservative TLB fallback separately emits up to 63
ASID invalidations, each with its own full barrier sequence.

## Landed and retained defaults

- [x] Batch Honeykrisp commands into one WDDM submission.
- [x] Publish GPU input ownership once, after the final possible lock drop.
- [x] Retain unchanged read allocations by allocation generation.
- [x] Use exact CPU-dirty spans for tracked private Honeykrisp mappings.
- [x] Preserve dirty snapshots across failed submission and commit only an
  accepted submission epoch.
- [x] Lazily materialize image mappings and use indexed shadow lookup.
- [x] Batch direct-page MDLs instead of mapping every 16 KiB page separately.
- [x] Keep present/scanout transactions outside the render-submit hot path.

## Active hardware iteration

- [ ] Replace Honeykrisp's per-submit BO-table clean scan with dirty and
  conservative bitset worklists. ARM64 ICD build and host suites pass;
  independent concurrency review and hardware measurement remain.
- [ ] Restore the requested VidMm cache class while keeping fallback shadow
  storage independently cached and elastic. KMD host, sanitizer and ARM64
  gates pass; hardware allocation census remains.
- [ ] Prove native IOMFB mode selection and A412 at 60 Hz before enabling the
  firmware-described 120 Hz timing.
- [ ] Enable a real WDDM hardware cursor only after preallocation, static caps,
  disabled-VidPN semantics, power replay and DCP ownership all pass hardware.

## Remaining bottlenecks, in order

- [ ] Publish a generation-qualified direct binding registry. Key entries by
  process/root identity, GPU VA, allocation generation, mapping generation,
  source PFN and cache class. Unknown, ambiguous or stale bindings stay on the
  exact clean path.
- [ ] Complete producer-side cross-CPU publication for WC mappings, then skip
  data-cache clean only for proven WC bindings. A submit-thread memory barrier
  alone cannot drain another CPU's store buffer.
- [ ] Replace repeated submit UAT walks with one mapping-generation-qualified
  resolution table shared by declared, plan, executable, read-retention and
  write-retention consumers. Preserve each consumer's failure policy.
- [ ] Split direct-publisher telemetry into map, flush and unmap time; then use
  a reserved VA window or persistent generation-invalidated aliases according
  to the measured split.
- [ ] Batch completion ring prepare/apply under one `DeviceLock`, notify
  dxgkrnl outside the lock, then reacquire once to commit the notified prefix.
  Never mark a terminal notified before `DxgkCbNotifyInterrupt` succeeds.
- [ ] Batch all fallback ASID TLB invalidations between one leading and one
  trailing barrier sequence. Count targeted/fallback reasons, ASIDs and ticks.
- [ ] Attribute DPC requests to display, AGX mailbox, terminal, preempt,
  paging, retry and poll producers before coalescing any source.
- [ ] Make the 2 ms completion poll adaptive after measuring no-progress polls
  versus doorbell-less completions it actually rescues.
- [ ] Reuse or right-size submit scratch storage and measure zeroing cost.
- [ ] Move to the stage-2 local-segment memory architecture after the current
  ownership model has no remaining measured large bottleneck.

## Efficiency and power gates

- [ ] Idle desktop produces no repeated whole-BO clean without a conservative
  foreign/raw owner.
- [ ] Idle polling and DPC rates decay without delaying a real completion.
- [ ] 60 Hz sustains compositor animation with no TDR, GPU fault, mailbox
  poison, missing D589 retirement or frozen flyout.
- [ ] 120 Hz sustains the same stability and leaves measurable submit,
  completion and memory-bandwidth headroom.
