# GPU performance checklist

This is the measured optimization queue for the Apple M2 Pro WDDM stack. A
box is checked only after the implementation has passed its stated gate.
Hardware-negative changes stay recorded in `HARDWARE-ITERATIONS.md` and do not
become performance claims.

## Current measured budget

The bounded 0.1.821 Steam plus cursor bracket is the current reference. Across
1,530 SubmitCommand calls and 1,523 real final synchronizations, total submit
CPU time was 3.122 ms/call and final synchronization was 2.327 ms/submit.
Declared synchronization was 1.696 ms, including 1.202 ms of WB cleaning.
It visited 1,980.5 and cleaned 1,952.5 unique 16-KiB pages per submit, or
30.5 MiB. Plan validation cost 0.435 ms, backing retention 0.508 ms,
materialization 0.136 ms, and publication 0.119 ms.

0.1.822 retained the same correctness contract while replacing the rejected
physical-owner cache with a bounded `DeviceLock`-epoch VA/leaf/class cache. Its
89-second Steam plus cursor bracket completed 2,134 real submits and 2,099
exact presents. Total CPU was 3.106 ms/SubmitCommand. Final sync was 2.429 ms,
but this bracket visited 2,287 direct candidates per submit, 15.5% more than
0.1.821; normalized final cost improved from 1.175 to 1.062 us/candidate.
Retention was 0.427 ms, plan validation 0.406 ms, direct publication 0.128 ms,
materialization 0.099 ms, and WB cleaning 1.122 ms. Translation and class hit
rates were only 6.59% and 0.82%, and cache misses redundantly repeated their
probe chain during publication. Remove that duplicate miss-side probe next.

WC-first and command-staging publication are now both proven. The bracket
recorded 3,053 local WC publications and zero broadcasts. Against the similar
0.1.819 capture, total submit CPU time fell 20.3%, final sync 29.9%, declared
sync 39.7%, cache-clean time 37.2%, and cleaned pages 44.3%.

The short 0.1.820 hardware baseline proves WC-first is the correct next
architecture. Across 24 compositor submits, declared synchronization fell to
0.974 ms, final synchronization to 1.291 ms, and total SubmitCommand CPU time
to 2.975 ms. WB cleaning fell to 1,099.5 pages per submit. The sample is not a
matched Steam A/B and therefore does not replace the 0.1.819 reference below.

0.1.820 also exposed one exact prerequisite before load testing: making the
command staging BO WC causes its early DMA gather to use the legacy broadcast
publisher before the final v5 run attaches the producer-release proof. Every
submit therefore recorded one local and one broadcast publication. 0.1.821
must bind the existing v5 proof to that early gather and restore broadcast
publication to zero without changing legacy or foreign behavior.

The latest healthy pre-failure 0.1.819 Steam/cursor capture recorded 1,580
SubmitCommand calls, 1,571 final synchronizations, and 1,517 exact presents and
scanout completions. Total submit CPU time was 3.915 ms per call; final
synchronization was 3.317 ms per real submit. This is still the frame-rate
limiter.

Declared read synchronization is 2.815 ms per submit. Direct cache cleaning is
1.914 ms of that cost and cleaned 5,505,721 unique 16-KiB pages in the capture,
about 3,504 pages or 54.8 MiB per submit. The entire declared path visited
5,538,153 unique pages. The remaining measured submit phases are backing
retention 0.383 ms, plan validation 0.338 ms, direct publication 0.149 ms,
VM publication 0.103 ms, materialization 0.099 ms, write retention 0.216 ms,
and read retention 0.042 ms.

The negotiated producer-release path removed the per-submit all-processor
rendezvous: 1,562 WC submissions used local publication and zero used the
broadcast fallback. Idle/completion admission is now the other large CPU sink.
The same clean interval created 46,201 scheduler-DPC generations and 4,644
completion drain passes, 4,618 of them empty, for only 1,571 real submissions.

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
- [x] Cache read-retention snapshots by exact VM, mapping generation, and
  ordered read vector.
- [x] Cache upper UAT walks for one submit epoch and re-read every live leaf.
- [x] Preallocate and reuse bounded submit scratch storage.
- [x] Deduplicate direct physical pages within each final synchronization.
- [x] Negotiate a Honeykrisp v5 producer release and use local WC publication;
  keep the all-processor path only for legacy, foreign, or unproven work.
- [x] Prefer WC for ordinary Windows Vulkan allocations and private staging;
  retain WB for explicit `HOST_CACHED` and shared/external executable memory.
- [x] Apply the v5 producer-release proof to the early WC command-buffer
  gather without changing its accounting or weakening legacy fallbacks.
- [x] Replace the saturated physical-owner hash with a bounded GPU-VA/leaf and
  direct-class cache scoped to one uninterrupted `DeviceLock` epoch.
- [x] Use native IOMFB and the firmware VRR timing contract for fixed 120 Hz.

## Active hardware iteration

- [x] Publish the WC command-staging gather with the validated v5
  `HOST_WRITES_RELEASED` proof. The 0.1.820 baseline recorded exactly one local
  and one broadcast WC publication per submit; 0.1.821 must retain WC-first
  while returning broadcast publication to zero.
- [ ] Replace the repeated declared direct-page census and whole-page clean
  with allocation dirty epochs and exact dirty ranges. Unchanged WB pages must
  not be visited or cleaned again; unknown foreign writers stay conservative.
- [x] Remove the low-hit shadow-owner hash from the submit hot path. Its 0.1.817
  hardware census recorded 6,935 hits against 2,480,837 misses and cannot repay
  hashing every lookup.
- [x] Return the empty VA-cache slot from a miss lookup and publish the exact
  walk through that stamped token in O(1). Preserve the 16-probe ceiling,
  70% load cap, exact slow path, and all v134 counter equations. The 0.1.823
  boot record saw 1,076,218 misses and 791,939 publishes with zero publication
  probes or publication-probe exhaustions.
- [ ] Fix the independent `0x101` clock watchdog preserved first on processor
  8 in `build/gputriage/irqstall-20260823-083135/` and again on processor 1 in
  `build/gputriage/823-hang/`. The KMD broadcast counter is zero, so do not
  restore per-submit IPIs; the held stacks implicate lost clock-interrupt
  delivery rather than the submit cache.
- [ ] Keep the native hardware cursor. Its DCP transactions and hit-testing are
  correct, but Steam plus sustained cursor traffic still triggers the system
  clock-watchdog failure and therefore has not passed the stability gate.

## Remaining bottlenecks, in order

- [ ] Make the complete v5 clean set carry reusable dirty epochs/ranges, then
  validate epochs instead of re-walking roughly 3,500 direct pages every
  submit. Preserve exact conservative handling for imported/shared memory.
- [x] Share one mapping-generation-qualified ownership/UAT resolution table
  among declared, plan, executable, read-retention, and write-retention
  consumers. 0.1.822 preserves each consumer's policy, but low hit rates and
  duplicate miss-side publication probing leave more work to remove.
- [ ] Convert KMD's second v5 attachment/executable walk to validation-only
  when Honeykrisp supplies a complete, generation-qualified plan. The current
  plan pass is 0.338 ms per submit.
- [ ] Make direct-page publication dirty-epoch/range driven rather than a
  census of every eligible page. Keep map, flush, and unmap telemetry separate
  until persistent aliases are proven worthwhile.
- [ ] Replace the 4-KiB VidMm to 16-KiB AGX shadow architecture with the local
  AGBP memory segment once current ownership has no remaining large hot-path
  cost. Preserve elastic fallback for incompatible imports.
- [ ] Batch completion ring prepare/apply under one `DeviceLock`, notify
  dxgkrnl outside the lock, then reacquire once to commit the notified prefix.
  Never mark a terminal notified before `DxgkCbNotifyInterrupt` succeeds.
- [ ] Batch all fallback ASID TLB invalidations between one leading and one
  trailing barrier sequence. Count targeted/fallback reasons, ASIDs and ticks.
- [ ] Demand-gate scheduler DPC, completion-poll, and auxiliary-ring producers
  by exact work generation. Empty completion drains must decay to zero at
  idle; keep a bounded rescue only for measured doorbell-less completions.
- [ ] Attribute remaining DPC requests to display, AGX mailbox, terminal,
  preempt, paging, retry, and poll producers before coalescing any source.

## Efficiency and power gates

- [ ] Idle desktop produces no repeated whole-BO clean without a conservative
  foreign/raw owner.
- [ ] Idle polling and DPC rates decay without delaying a real completion.
- [ ] 60 Hz sustains compositor animation with no TDR, GPU fault, mailbox
  poison, missing D589 retirement or frozen flyout.
- [ ] 120 Hz sustains the same stability and leaves measurable submit,
  completion and memory-bandwidth headroom.
