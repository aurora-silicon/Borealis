# Apple AGX WDDM hardware iterations

This is the append-only record for driver packages that were actually loaded
on hardware. Each entry identifies the tested artifact, the bounded test, and
the observed result. A failed experiment remains here when the next version
supersedes its implementation.

## 0.1.808.0 - one-second DCPEP allowance rules out endpoint latency

- Date: 2026-08-23
- Target: J414s, 3024x1964, default 120 Hz candidate
- Package state: sole ranked package `oem350.inf`, version `0.1.808.0`
- KMD SHA-256:
  `28205288D17CF35FA1673E50FBFE53ED2F12DBDF3AD287A44BA6E1FF8DF3E14A`
- Honeykrisp SHA-256:
  `A5F3EBC00ABE282D5F3421C506ED0BBFE696C8986CA86D70D9CF214C79E393C9`
- Change: retain 0.1.807's Asahi endpoint order and terminal dirty-epoch
  handling, but give DCPEP InitComplete Asahi's one-second AFK
  application-endpoint allowance instead of 500 ms. No timing, mode,
  scanout, or GPU-submit behavior changed.
- Verification before deployment: AppleDcp normal plus ASan/UBSan behavior
  suites, strict unified ARM64 `/O2 /W4 /WX`, packed-u64 code generation,
  queue/TDR/linked-stack, catalog, signature, and package gates passed.
- Hardware result: negative startup after live deployment and one physical
  reset. SYSTEM endpoint `0x20` completed. DCPEP sent SetShmem word
  `0x0100100100000040` for DVA `0x10010010000`, then observed zero endpoint
  messages and zero callbacks over 66 polls / 1,011,541 us. StartDevice ended
  `CM_PROB_FAILED_POST_START` at RTKit stage one; iBoot AFK, IOMFB, timing
  selection, scanout, and GPU submission never ran.
- Verdict: reject the latency hypothesis and do not lengthen another timeout.
  Preserve the ordering/containment fixes and resolve the DCPEP shared-memory
  visibility, doorbell, coherency/barrier, or firmware-epoch discrepancy
  against Asahi.
- Preserved evidence: `build/gputriage/808-120-1s/`; exact start-record SHA-256
  `1CCA57DC15FB42CD9993BE305C3A64FAD0FD4302451C0A4FC367097FC983054D`.

## 0.1.807.0 - Asahi endpoint order fixed; DCPEP still misses 500 ms

- Date: 2026-08-23
- Target: J414s, 3024x1964, default 120 Hz candidate
- Package state: sole ranked package `oem348.inf`, version `0.1.807.0`
- KMD SHA-256:
  `C79187505B70F2BCAA28C3A8D01FE6A5C64CAB05F1F2B9498164EAFCCDD63AC8`
- Honeykrisp SHA-256:
  `BB8C8F680FE54C84D2FC52D6DE49BAB42F24C09855C523D56FE88E557AA71776`
- Change: in IOMFB mode, complete SYSTEM endpoint `0x20` before starting
  DCPEP `0x37`, matching Asahi Linux and m1n1. Treat any failure after
  `SetShmem` as terminal for the shared RTKit epoch rather than stopping the
  DCPEP parser and continuing into iBoot AFK. Pass the 120 request into Boot
  and latch it only at the post-AFK timing boundary. Keep the DCPEP deadline
  at 500 ms to isolate endpoint ordering.
- Verification: AppleDcp and AppleDisplay normal plus ASan/UBSan suites, the
  full WDDM normal plus ASan/UBSan suite, kernel safety, strict ARM64
  `/O2 /W4 /WX`, packed-u64 codegen, queue/TDR/linked-stack, catalog,
  signature, and package gates passed.
- Hardware result: negative startup. A physical-reset boot with the default
  120 gate ended `CM_PROB_FAILED_POST_START`. SYSTEM completed successfully;
  DCPEP transmitted `SetShmem` for DVA `0x10010010000`, received zero endpoint
  messages, and timed out after 504.873 ms / 34 polls. The driver returned at
  RTKit stage one and did not enter iBoot AFK, eliminating 0.1.806's secondary
  dirty-FIFO handshake failure. IOMFB and timing selection never ran.
- Verdict: keep the ordering and containment fixes, reject 0.1.807 as a
  startup milestone, and fix forward. Test Asahi's one-second per-endpoint
  allowance next; only then consider its three-second whole-DCP readiness
  window.
- Preserved evidence: `build/gputriage/807-120-order/`.

## 0.1.806.0 - publication fix built; default 120 policy rejects startup

- Date: 2026-08-23
- Target: J414s, 3024x1964, explicit 60 Hz control and default 120 Hz candidate
- Package state: sole ranked package `oem350.inf`, version `0.1.806.0`
- KMD SHA-256:
  `4DF8EBAD3A5E8F3CF37AE2A24EE43B4DDFCB3977601AFDD34E818BE45261D2AB`
- Honeykrisp SHA-256:
  `AD9835132D3DD10A049870457489BB62D34AC1CEFE6243262C53F5EA85D45CDE`
- GPU change: accept only cyclic forward firmware consumer-`rptr` progress
  through the pre-publication `wptr`, preventing a legitimate concurrent drain
  from becoming stage-31 STALE plus failed rollback. Retire the transient
  DeviceLock-held publication counter on every SubmitCommand exit; durable
  queue and completion ledgers retain accepted work.
- Display change: retain the selectable fixed-120 implementation, require an
  open IOMFB client before selecting/advertising 120, default the package gate
  on, and retain explicit zero as the 60 Hz hardware bisect.
- Test cleanup: removed 45 whole source-shape test files, 44 source-only methods
  from mixed tests, and 20 dead runner calls. This deleted 8,658 lines without
  deleting compiled behavioral, sanitizer, parser, ABI, or PowerShell execution
  tests; all retained suites passed.
- Verification before deployment: full WDDM, AppleDisplay, and command-stream
  normal plus sanitizer suites; strict ARM64 `/O2 /W4 /WX`; packed-u64
  code-generation, queue-create/TDR/linked-kernel stack gates; package,
  catalog, signature, and shipped-artifact checks passed.
- 120-default result: negative on two physical-reset boots. StartDevice stopped
  at DART-adopt/takeover with `STATUS_IO_TIMEOUT`, leaving
  `CM_PROB_FAILED_POST_START`. The exact second record shows DCPEP `SetShmem`
  transmitted to DVA `0x10010008000`, zero endpoint messages for 515.553 ms,
  `ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT`, and then iBoot AFK handshake timeout.
  Timing count was zero and IOMFB did not open, so the timing selector itself
  had not executed.
- Same-binary 60 control: after setting only `EnableFixed120Hz=0` and physically
  resetting, the driver reached `CM_PROB_NONE`; DCPEP received `InitComplete`
  in 47.799 ms, IOMFB opened, DWM/Explorer remained responsive, 154 GPU
  submissions completed, and scanout reached 145/145 with no TDR or new dump.
  Restoring the value to one and physically resetting reproduced the endpoint
  silence.
- Verdict: reject 0.1.806 as the default configuration and do not claim the
  publication fixes load-qualified. The fixed-rate flag has no source read
  before either timeout; the actionable Asahi mismatch is that Linux/m1n1
  starts SYSTEM endpoint `0x20` before DCPEP `0x37`, while Windows starts and
  waits on `0x37` before starting `0x20`. Preserve all changes, correct that
  ordering, and test the unchanged 60 path plus the post-IOMFB 120 path
  independently in 0.1.807. The 120 A408 path already sets Asahi's three
  non-zero constant VRR timestamps; it is not a timing-only switch.
- Preserved evidence: `build/gputriage/806-start-fail/`,
  `build/gputriage/806-60-control/`, and `build/gputriage/806-120-repro/`.

## 0.1.805.0 - allocation-granular read retention accepted; publication preempt wedges

- Date: 2026-08-23
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.805.0` reached
  the desktop with `CM_PROB_NONE`, DWM and Explorer responsive
- KMD SHA-256:
  `48DA85FD282611F3FE60887656C9F36A075C73A2BD463EA975DE5CC8A6898D58`
- Honeykrisp SHA-256:
  `184D374916B0D942F1DFEDC6D0A3B0CFC69C1326024D63C701B6963B61AC4C38`
- Change: cache an exact complete read vector by VM page-table generation and
  retain one mapping reference per distinct shadow allocation, rather than
  one submission reference per native page. Cache hits skip the UAT read walk.
  Mutation, destroy, and teardown invalidate the snapshot; allocation failure
  falls back to the former exact per-page path.
- Verification before deployment: focused behavioral tests and their
  ASan/UBSan variants, all normal and sanitized host gates, strict ARM64 WDK
  build, packed-store code generation, queue/TDR and linked-kernel stack gates,
  catalog coverage, signature, package, and shipped-artifact checks passed.
- Performance result: 143 boot/logon/desktop submissions produced 97 exact
  hits, 46 misses, zero build/fallback/acquire failures, and 44 invalidations.
  The cache avoided 1,285,977 native-page visits and 237 allocation acquires;
  the whole boot acquired only 69 distinct read-allocation references.
  Read-retention cost was 270,938 ticks, 0.079 ms per submit versus 1.309 ms in
  the accepted 0.1.804 bracket. Total measured SubmitCommand cost was 1.549 ms
  versus 2.741 ms. The total comparison is directional because the desktop
  froze before the intended Steam bracket; the exact cache counters directly
  prove the retained-work reduction.
- Stability result: negative. The desktop initially rendered better, then
  froze before Steam. The persisted SSH-readable TDR record shows one
  submission-publication owner alive, `accepted=0`, `publication_in_flight=1`,
  preempt FIFO depth one, and scheduler DPC generations `4257/4257`. The last
  transport snapshot is committed and irreversible; independently, the first
  SubmitCommand failure is publication-prepare stage 31 with
  `STATUS_DEVICE_HARDWARE_ERROR`, followed by failed publication rollback at
  poison site 17. Recovery poisoned completion/mailbox state and the last-resort
  restart failed at stage 15 (`ASC_REBUILD_GRAPH`) with
  `0x80000011` (`STATUS_DEVICE_BUSY`). The timeout fence census was empty and
  there was no GPU fault. The normal live diagnostic escape blocked after the
  intentional adapter wedge; the registry snapshot remained available.
- Verdict: accept allocation-granular read retention and keep it enabled, but
  reject 0.1.805 as a stability milestone. Fix the publication-rollback /
  preempt handoff forward on top of this version; do not restore per-page
  retention.
- Preserved evidence: current-epoch logs under
  `build/gputriage/logs-20260823-004630-805-hung-desktop/`.

## 0.1.804.0 - acknowledged preempt retirement accepted

- Date: 2026-08-23
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.804.0` reached
  the desktop with `CM_PROB_NONE`, DWM and Explorer responsive
- KMD SHA-256:
  `7C908CED51F2A4998C0B5431912793EB536CD4BA006BEBEF9C72C084548B7AB2`
- Honeykrisp SHA-256:
  `A09C5B173667CA24FFFD239BB2195D5D3C4B2DB6065D4A302878C857F4DCAD4C`
- Honeykrisp source: combined native-timeline/lazy-image commit
  `44D18765FF6BD3CAE65FE20A334D01A8918DDBBF`
- Root cause: after publishing `DMA_PREEMPTED`, dxgkrnl acknowledged the
  scheduler DPC generation. With no ordinary GPU or fence work left,
  `AgxwCompletionPollWorkOutstanding()` rejected `WAIT_DPC`; the PASSIVE owner
  never popped the preemption FIFO and Windows later TDR'd an idle GPU.
- Change: a reached scheduler-DPC generation now counts as pending PASSIVE
  preemption work. Existing admission closure, generation ordering, wrap, and
  replay behavior is unchanged.
- Verification before deployment: 693 focused completion checks, the
  ASan/UBSan completion suite, all normal and sanitized WDDM host gates,
  kernel-safety checks, strict ARM64 WDK build, code-generation, stack, CFG,
  PE, catalog, signature, and package checks passed.
- Hardware result: a 90-second Steam bracket completed 224 SubmitCommand calls,
  222 successful final-sync passes, and 170 exact scanouts. Boot-time preempt
  state reached scheduler-DPC generation six and retired to `transaction=0`.
  There was no TDR, GPU fault, submit failure, firmware-down transition,
  mailbox poison, scanout mismatch, DWM restart, or WER entry. The adapter,
  DWM, Explorer, and Steam remained responsive; after Steam exit the desktop
  remained healthy.
- Performance result: the retained lazy-image path measured 2.741 ms per
  SubmitCommand, 0.463 ms per final sync, and 0.044 ms for the UMD-declared
  source. Each successful sync considered 357.1 native pages or 5.58 MiB.
  Read retention is now the largest measured stage at 1.309 ms per sync.
- Verdict: accept acknowledged-preempt retirement and keep it enabled. This is
  a bounded regression/stability acceptance, not final 60 Hz acceptance. Next
  eliminate the all-live read-retention walk, then cooperative private DXVK
  producer tracking.
- Preserved evidence: `build/gputriage/preempt-retire-804/`.

## 0.1.803.0 - lazy image mapping cuts sync bytes 97%; preemption rejects stability

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.803.0` reached
  the desktop with `CM_PROB_NONE`, DWM and Explorer responsive
- KMD SHA-256:
  `033BDACDFD7BCB47DEF20FC7F2B268A8A3FC6ABBAC3CDAAE475369C7AE9B1801`
- Honeykrisp SHA-256:
  `D4CEE3CA6B44938C5962111C96F0EE0D24BDE032A0C5AC8A8C4B5E6CF07C1EBC`
- Honeykrisp source: combined native-timeline/lazy-image commit
  `44D18765FF6BD3CAE65FE20A334D01A8918DDBBF`
- Change: image binding stores BO and allocation-offset metadata without
  raw-mapping every image plane. Host image copies map private planes through
  tracked ownership on demand and publish conservative allocation-relative
  spans. Arbitrary Vulkan and foreign mappings remain whole-BO conservative.
- Verification before deployment: focused host-copy tests passed normally and
  under ASan/UBSan; 9,692 D3DKMT checks, scanout normal/sanitized, ARM64 and x64
  SDK ABIs, ARM64 cross-build, PE audit, catalog, signatures, and package gates
  passed.
- Performance result: two independent cold-boot Steam brackets reduced
  candidate backing from 207.15 MiB on 0.1.802 to 5.34 and 5.67 MiB per
  successful submit. UMD-declared sync fell from 12.402 to 0.043--0.055 ms,
  final sync from 12.750 to 0.598--0.789 ms, and whole SubmitCommand CPU cost
  from 15.274 to 3.285--4.323 ms. This is a 97% byte reduction and remains the
  default architecture.
- Stability result: the first bracket completed 233 SubmitCommand calls and
  225 exact scanouts; the retry completed 181 calls and 175 scanouts. Both then
  hit one recovery attempt at stage 21 with `0xc0000483`, firmware-down five,
  mailbox poison one, and a secondary DWM `udwm.dll` `0xc00001ad` restart.
  There were no submit, backing, allocation, elastic, or census failures.
- Verdict: accept the performance change, reject 0.1.803 as a stability
  milestone, and fix forward. Preemption recovery remains a dedicated parallel
  workstream. Next attribute and eliminate recurring private DXVK mapped-chunk
  declarations with exact suballocation producer epochs.
- Preserved evidence: `build/gputriage/lazy-image-803/`.

## 0.1.802.0 - native WDDM timeline accepted; whole-BO sync unchanged

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.802.0` reached
  the desktop with `CM_PROB_NONE`, DWM and Explorer responsive
- KMD SHA-256:
  `08FE4650785C995F2D964D63163901D34D38180A98EDE60491A4A6E5103DCA27`
- Honeykrisp SHA-256:
  `11876CC8E27125397B04CB5D072AB51DC5B834741215AD79BA718265204C226B`
- Honeykrisp source: commit
  `4A05883604A7E65F1DC6D9E1704B52E5E903BE95` on
  `codex/honeykrisp-d3dkmt-native-timeline`
- Change: propagate WDDM monitored-fence wait-before-signal capability from
  the D3DKMT sync provider into Vulkan. Mesa selects native timeline mode and
  immediate queue submission, eliminating the assisted timeline submit worker
  implicated in the 0.1.799 DWM stale-`hk_cs` access.
- Verification before deployment: behavioral provider tests passed normally
  and under ASan/UBSan; 9,692 D3DKMT checks, scanout normal/sanitized, ARM64 and
  x64 SDK ABIs, ARM64 cross-build, PE audit, catalog, signatures, and package
  verification passed.
- Clean hardware result: after an independent cold boot, a 45-second Steam
  bracket completed 196 SubmitCommand calls, 194 final-sync passes, and 171
  exact scanouts. No TDR, fault, submit failure, firmware-down state, mailbox
  poison, allocation failure, elastic spill, DWM restart, or WER entry
  occurred. The adapter, DWM, and Explorer remained healthy after Steam exit.
- Performance result: total submit cost was 15.274 ms, final sync 12.750 ms,
  and the UMD-declared source 12.402 ms per successful submit. The clean vector
  still considered 207.15 MiB per submit. This iteration removes a queue hop
  and lifetime race; it does not address whole-BO publication.
- Contaminated run: a prior full DWM process dump suspended the compositor
  during load and coincided with a TDR after six submissions. Recovery failed
  at stage 21 with `0xc0000483`; DWM restarted after a secondary `udwm.dll`
  `0xc00001ad` exception. Preserve this negative result, but do not treat the
  invasive dump run as a clean native-timeline rejection.
- Verdict: accept native timeline/immediate submit as the default and keep the
  contaminated result visible. Next hardware-test lazy image-plane mapping,
  then implement private DXVK suballocation producer epochs and exact ranges.
- Preserved evidence: `build/gputriage/native-timeline-802/`.

## 0.1.801.0 - indexed firmware heap accepted; final sync is now dominant

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.801.0` reached
  the desktop with `CM_PROB_NONE`, DWM and Explorer responsive
- KMD SHA-256:
  `A3D21878FA2EC5AD274C04C5E517F9AFE51F86B1F134F2213562348B02E38FF2`
- Change: replace repeated 512-slot firmware-heap scans with a DVA-ordered
  occupied list, two-level free-slot bitmap, FIFO garbage queue, and bitmap
  rollback validation. Diagnostics count actual indexed node and gap visits.
- Verification before deployment: focused heap tests and the complete AGX
  command-stream, WDDM normal, and ASan/UBSan suites passed, including 427
  contract and 689 completion checks. Strict ARM64 `/O2 /W4 /WX`, codegen,
  stack, package, catalog, embedded-signature, and signing gates passed.
- Heap result: a 45-second Steam bracket added 9,044 reservations. They
  averaged 140.25 occupied-node visits, 155.84 gap visits, and exactly one
  free-slot bitmap lookup. Global plus VM reserve cost fell from 11.681 ms per
  SubmitCommand on 0.1.800 to 0.0425 ms, about 275x cheaper.
- Submit result: 224 SubmitCommand calls and 222 successful final-sync passes
  completed. Whole submit CPU cost fell from 20.292 to 13.665 ms. Final sync is
  now 11.762 ms, about 86% of the total, and considers 207.83 MiB per submit;
  the UMD-declared source alone costs 11.424 ms.
- Stability result: 197 exact scanouts completed. No TDR, GPU fault, submit
  failure, firmware-down state, mailbox poison, allocation failure, elastic
  backing, cached spill, or new DWM WER entry appeared. After Steam exited,
  the adapter remained `CM_PROB_NONE` and DWM and Explorer were responsive.
- Verdict: accept the indexed allocator and keep it enabled by default. This
  is a bounded optimization acceptance, not final stability or 60 Hz
  acceptance. Next remove Honeykrisp's false image-plane maps and whole-BO
  dirty declarations; native WDDM timeline semantics should independently
  remove its redundant submit worker and command-buffer lifetime race.
- Preserved evidence: `build/gputriage/indexed-heap-801/`.

## 0.1.800.0 - attribution accepted; linear heap scan is the largest CPU cost

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.800.0` reached
  the desktop with `CM_PROB_NONE`, DWM and Explorer alive
- KMD SHA-256:
  `23CD8E3E07812DD4AD1D0D914B15511D1B24A8A435832EC0D90B6B4CAE54FBB9`
- Change: observation-only diagnostics v125, 12,336 bytes, attribute every
  backing stage, heap reservation scan, firmware-cache flush, final-sync
  source, and direct physical page candidate/unique/duplicate/overflow count.
  Allocation, synchronization, scheduler, and display policy are unchanged.
- Verification before deployment: the complete normal and ASan/UBSan suites,
  427 contract checks, 689 completion checks, strict ARM64 `/O2 /W4 /WX`,
  code-generation and stack audits, package completeness, catalog coverage,
  embedded signatures, and signing passed.
- Baseline result: the diagnostic record matched the source ABI exactly. At
  desktop settle, 160 submissions recorded zero TDR, fault, poison,
  firmware-down state, backing failure, create-allocation failure, elastic
  backing, cached spill, or display mismatch. Fixed backing held 14,902 pages.
- Heap result: before the existing preemption/TDR failure stopped useful work,
  the Steam bracket added 18 SubmitCommand calls and 2,746 heap reservations.
  Those reservations performed 248,208,896 node inspections, 484,783 gap
  inspections, and 412,144 free-slot inspections: 90,389 node inspections per
  reservation. Global reserve cost 8.549 ms and VM reserve cost 3.132 ms per
  SubmitCommand. This measured 11.681 ms makes the linear heap allocator the
  largest current CPU bottleneck.
- Final-sync result: 16 successful sync passes declared 140.41 MiB and cost
  5.652 ms per submit. Derived plan, compute-executable, and render-meta passes
  cost 0.387, 0.006, and 0.124 ms; direct publish cost 0.166 ms. The physical
  census recorded 9,495.6 candidate pages, 8,979.6 unique pages, and exactly
  516 duplicate pages, 8.06 MiB, per submit with zero overflow. UMD whole-BO
  declarations dominate KMD duplicate publication.
- Stability result: only nine new presents completed before one TDR attempt
  failed at ASC restart stage 21 with `0xc0000483`. Completion poison reached
  one, firmware-down five, mailbox poison one, and two preemption terminals
  remained queued. No GPU fault report, backing/allocation failure, elastic
  growth, or cached spill occurred. The version is rejected as a stability
  milestone but its observation-only counters remain useful.
- Verdict: keep diagnostics v125. Land the already-validated indexed heap
  allocator next, then remove Honeykrisp's unconditional image-plane raw maps
  and make v5 derived sync validation-only as separately attributable changes.
- Preserved evidence:
  `build/gputriage/submit-substage-800/{baseline.txt,steam-after.txt,failure-status.txt}`.

## 0.1.799.0 - private shadow demand paging accepted; Fast-IPI crash remains

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.799.0` reached
  the desktop with `CM_PROB_NONE` and the visible name `Apple M2 Pro GPU`
- KMD SHA-256:
  `26D388F00C318A4FE29AD0DB3ADD45F8CEA34C3A1106AC08BEFC7471B9A4B1D5`
- Honeykrisp UMD SHA-256:
  `736B12939BB9083709FA83649C03D0ADB34583022AE55157A9B3CC6D1B366F2F`
- Change: ordinary VM-private, non-shareable allocations reserve shadow
  metadata but lease a physical page only for a fragmented 16 KiB UAT leaf.
  Abort, unbind, direct-backing transition, and destroy return that exact page.
  Shared/imported/display-capable allocations remain eager. The fixed AGBP is
  split evenly between cached and noncached pages with bounded cross-zone spill
  and a four-donor reserve; these allocation paths no longer invoke elastic
  runtime contiguous allocation.
- Verification before deployment: the complete normal and ASan/UBSan host
  suites, 689 completion checks, ARM64 `/O2 /W4 /WX`, code-generation and stack
  audits, package completeness, catalog coverage, and signing passed.
- Memory result: the first cold boot reached the desktop, avoiding 0.1.798's
  startup contiguous-allocation `0x133`. The settled desktop held 14,897 fixed
  native pages. A bounded Steam bracket added only 2,706 pages, 42.28 MiB, and
  ended at 17,603 pages with a 17,711-page high-water mark. Elastic usage,
  elastic failures, cached spills, backing failures, and allocation failures
  remained zero. Keep this optimization enabled by default.
- Performance result: 293 SubmitCommand calls and 291 successful submissions
  advanced during the approximately 50-second Steam bracket. Total CPU cost
  was 15.251 ms per DDI call. Per successful submit, backing and retention cost
  3.818 ms, final synchronization 11.173 ms, materialization 0.109 ms, and
  publication 0.208 ms. Final synchronization declared 206.25 MiB per submit.
  The display path completed all 264 new presents, but the producer supplied
  only 5.28 presents/s and 5.86 submits/s.
- Wakeup result: the same bracket added 10,676 scheduler-DPC requests and 9,199
  entries, 213.5 requests/s and 184.0 entries/s. This is disproportionate to
  the submission rate and remains an idle-power and CPU-efficiency target.
- Stability result: no TDR, GPU fault, poison, firmware-down state, submit
  failure, or display mismatch was recorded before the system stop. DWM first
  faulted with `0xc0000005` in `vulkan_asahi.dll` at offset `0xe23b0`. The guest
  then stopped at 3:56.776 uptime with private all-zero `0xC8`, bucket
  `nt!KiInterruptException+0x484`. The dump's stack explicitly replays the
  clock interrupt through `KiPlayInterrupt -> KeClockInterruptNotify` before
  overflowing. Live HV stacks place a different CPU in
  `MiCopyOnWrite -> MiCopyPage` waiting in `KiIpiWaitForRequestBarrier`. The
  earlier dump established a full 15-entry deferred-interrupt replay list of
  duplicate priority-13 clock interrupts. This remains a lost or stalled
  Fast-IPI completion problem amplified into `0xC8` by m1n1's timer repost, not
  a reason to restore eager private shadows.
- UMD fault attribution: byte-identical `.text` in the packaged and unstripped
  DLL resolves RVA `0xe23b0` to `queue_submit` reading `cs->type` while walking
  `cmdbuf->control_streams`. The list node is corrupt or already freed. This is
  a separate Honeykrisp command-buffer lifetime defect, not a KMD allocation
  callback fault.
- Invalid benchmark: the stale guest triangle binary failed device creation
  with `DXGI_ERROR_SDK_COMPONENT_MISSING` after requesting the unavailable D3D
  debug layer. Its wrapper reported a mathematically invalid FPS value. No FPS
  result is accepted for this iteration.
- Verdict: accept the private demand-backing architecture and reject the whole
  version as a stability milestone. The largest measured GPU-driver target is
  now exact final synchronization using dirty and mapping epochs, physical-page
  deduplication, and tracked host-copy ranges. Resolve the UMD lifetime and
  AIC/Fast-IPI failures in parallel.
- Preserved evidence: `build/gputriage/sparse-799-baseline.txt`,
  `build/gputriage/sparse-799-steam-after.txt`,
  `build/gputriage/sparse-799-steam-delta.txt`, and
  `build/gputriage/sparse-799-steam-crash/`. The new minidump SHA-256 is
  `7890013F2BFE2BD229E360EB8382FB0AEE03A1FB63213F4F843E7B767A61BB38`.

## 0.1.798.0 - worker churn fixed in source; boot rejected on runtime contiguous allocation

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.798.0` loaded
  with `CM_PROB_NONE` and the visible name `Apple M2 Pro GPU` on the retry boot
- KMD SHA-256:
  `7FC88248C6E96A89E5DCA1FA408E6FD1A2051D9AA591DF0AD00D533E55827477`
- Honeykrisp UMD SHA-256:
  `736B12939BB9083709FA83649C03D0ADB34583022AE55157A9B3CC6D1B366F2F`
- Change: empty or admission-closed dependency pumps no longer manufacture a
  zero-reference wake. NEEDS_DPC and WAIT_DPC now rely on their exact scheduler
  callback instead of a 500 microsecond PASSIVE poll. Retained entries are
  serviced only during replay, and worker ownership is dropped before a tail
  requeue. QueryAdapterInfo no longer maps and scans about 24.8 MB of live
  scanout memory while holding `DeviceLock`.
- Verification before deployment: the complete normal and ASan/UBSan host
  suites, 689 completion checks, ARM64 `/O2 /W4 /WX`, code generation and stack
  audits, package completeness, catalog coverage, and signing passed. The boot
  artifact retained m1n1 commit `9060bb34e89a46542fc0814734c5b890eb8191ae`,
  including the accepted Steam/TLBI fix.
- Hardware result: the first cold boot entered LogonUI but froze during the
  transition to the desktop. The panel later displayed a Windows stop screen.
  A cold-boot retry reached the desktop with the exact package and
  `CM_PROB_NONE`, so package binding and basic initialization are not the
  rejection cause.
- Retry bracket: 12 Start, Search, and Control Center cycles completed in
  22.606 seconds. All 33 new preempts and all 227 presents completed, with no
  TDR, fault report, poison, firmware-down state, submit failure, or display
  mismatch. Only 9.61 presents/s reached the panel, so throughput remains far
  below the 60 Hz target.
- Worker result: 763 requests produced 361 enqueues, 361 entries, and 361 exits;
  peak concurrency stayed at one. The 0.1.797 20.9x enqueue-to-entry
  amplification is gone. Deferred preemption required 134 attempts for 33
  successful notifications, 4.06 attempts per notification instead of
  163.39. Keep this fix.
- Remaining costs: 452 SubmitCommand calls averaged 21.118 ms total. The 446
  successful submissions averaged 12.373 ms in backing and retention, 7.336
  ms in final synchronization, 0.348 ms in materialization, and 0.165 ms in
  publication. Final synchronization declared 201.20 MiB per successful
  submit. Fixed-pool failures added 652, and the elastic pool grew by 18,608
  native pages, 290.75 MiB, in only 23.611 seconds. The retry therefore
  confirms both dominant performance targets and the first boot's exhaustion
  mechanism.
- Exact crash: WinDbg reports `DPC_WATCHDOG_VIOLATION` `0x133`, subtype
  `SINGLE_DPC_TIMEOUT_EXCEEDED`, at 48.485 seconds of uptime. CPU4's active DPC
  was `nt!KiSwapDirectoryTableBaseTarget`; its DPC time count and limit were
  both `0x500`. CPU8 had another instance queued.
- Root cause: CPU0 called `MmAllocateContiguousMemorySpecifyCacheNode` from
  `AgxwBackingPoolElasticAllocateLocked` for a 272 KiB raw chunk: sixteen native
  16 KiB pages plus one alignment page. Cached AGBP exhaustion during eager
  shadow provisioning therefore forced Windows MM to trade pages and issue a
  cross-CPU address-space swap while the allocation path was inside a dxgkrnl
  DDI and the driver's `DeviceLock`. The target MM DPC exceeded the watchdog
  limit. This is a driver memory-architecture failure, not a display DPC.
- Verdict: keep the 0.1.798 scheduler and diagnostics changes, but reject the
  version for stability. Remove runtime contiguous allocation from startup and
  submit-sensitive paths. Provision ordinary private shadow pages only when a
  fragmented UAT leaf needs them, then measure fixed-pool pressure and worker
  counters on the next version.
- Preserved evidence: `build/gputriage/worker-storm-798/boot1/082226-18531-01.dmp`,
  `build/gputriage/worker-storm-798/boot2/{before,after}.txt`, and
  `build/debug-snapshots/20260822-215453-0.1.798-logon-transition-freeze-framebuffer/`
  in the primary checkout.

## 0.1.797.0 - preemption transaction accepted; worker storm and throughput rejected

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.797.0` reached
  the desktop with `CM_PROB_NONE` and the visible name `Apple M2 Pro GPU`
- Change: every preemption transaction atomically closes submit admission,
  drains only pre-boundary owners, stages post-boundary submissions, binds the
  PREEMPTED terminal to its exact scheduler-DPC generation, and reopens
  admission only after dxgkrnl consumes that terminal.
- Stability result: all 14 preemption requests completed. There was no terminal
  FIFO residue, TDR recovery, completion poison, firmware-down state, submit
  failure, or display-token mismatch. All 378 presents completed exactly.
- Performance result: 433 submissions averaged 16.875 ms total: 6.260 ms in
  backing and retention, 9.594 ms in final synchronization, 0.112 ms in
  materialization, and 0.202 ms in publication. The cached VM gain remained,
  but the desktop was still visibly below the 60 Hz target.
- Exact worker defect: only 990 initial work-item enqueues produced 20,888
  worker entries. Tail self-requeue accounted for 19,898 entries. The driver
  coalesced 41,408 additional requests and performed 19,933 preemption retry
  passes for 122 successful publications. Worker concurrency peaked at three.
  Empty dependency pumps acquired and released admission references while the
  gate was closed, creating two redundant wakes per worker.
- Additional diagnostic defect: diagnostics v124 queried live primary content
  by mapping and scanning about 24.8 MB under `DeviceLock`. The query could
  wedge behind dxgkrnl stop/reset serialization and created an unsafe cached
  alias to scanout backing.
- Verdict: accept and keep the full preemption transaction. Reject throughput.
  Eliminate zero-work worker requeues and remove live scanout content reads from
  QueryAdapterInfo before changing backing or synchronization policy.

## 0.1.796.1 - performance accepted; boot rejected on open preemption admission

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.796.1` loaded
  with `CM_PROB_NONE` and the visible name `Apple M2 Pro GPU`
- KMD SHA-256:
  `AFCECBABCA4AA6BC3A90C9AE6101441A86CB586B4B3E265FDB7AE77E01871CC7`
- Honeykrisp UMD SHA-256:
  `F7B284D1685DF1D48BDDD72854B995B46CCC539ED1DD7A71AC60C0090ED7CE49`
- Change: WDDM VM backing now uses a stable write-back CPU mapping. AttrIdx2
  shared allocations publish through the coherent GPU/FW domain with one
  release barrier. AttrIdx0 private allocations retain exact native-page
  cleaning. Cached VM leases cannot spill into the noncached pool alias.
- Verification before deployment: the complete normal and ASan/UBSan host
  suites, ARM64 `/O2 /W4 /WX`, packed-store and linked-stack audits, package
  completeness, catalog coverage, and signing passed. Diagnostics v124 and
  the 11,968-byte record matched on hardware.
- Performance result before the failure: 47 real submissions averaged 8.080
  ms total, 2.747 ms backing/retention, 4.979 ms final synchronization, and
  0.112 ms materialization. Against the 0.1.795 warm bracket, materialization
  fell from 17.118 ms to 0.112 ms per call, a 99.34% reduction. Shared VM
  publication covered 176,324,608 bytes and 10,762 native pages without a
  cache clean. Ten private transactions cleaned exactly 1,556,480 bytes over
  95 pages in ten runs with zero fallback.
- Failure: the interactive desktop session existed, but the panel retained a
  LogonUI frame. The adapter had already entered one failed TDR recovery.
  dxgkrnl issued three preempts while one submission was admitted. None could
  be acknowledged immediately. All three notifications and all AGX pipe work
  eventually completed, but only after the scheduler deadline. Reset then
  failed at ASC restart stage 21 with `0xc0000483`, latched completion and
  mailbox poison, and recorded five firmware-down sites. DWM faulted in
  `udwm.dll`; Explorer faulted in `dxvk_d3d11.dll` and restarted.
- Display exclusion: 88 of 88 presents received exact completions, no flip was
  pending, and no display token mismatch occurred. The stale LogonUI image was
  the consequence of the poisoned render adapter and compositor crash, not a
  scanout completion failure.
- Root cause: 0.1.792 closed the measured terminal-publication lost wakes, but
  the full admission-closed preemption transaction was still isolated on
  `codex/gpu-preempt-admission` and was not in this package. A preempt could
  therefore race an admitted submission and wait for an unbounded global
  drain instead of establishing an exact scheduler boundary.
- Verdict: retain the cached/coherent VM publication optimization. Reject this
  boot for stability. Integrate the full admission-closed transaction, stage
  post-boundary submissions, bind PREEMPTED to its exact DPC generation, and
  reopen admission only after dxgkrnl consumes that terminal.
- Preserved evidence: `build/gputriage/cached-vm-796/boot1/` and
  `build/gputriage/logs-20260822-210129-796-logon-stale/`.

## 0.1.795 - accepted attribution: uncached VM clear is 99.3% of materialization

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.795.0` reached
  the desktop with `CM_PROB_NONE` and the visible name `Apple M2 Pro GPU`
- KMD SHA-256:
  `00543E50DAA7A683A4B1613708890363F1849CE4FCF06707942D52DA06E1E540`
- Honeykrisp UMD SHA-256:
  `DAF1770EF988680277C6569CF80C30FF1046E8F9886F4AC0202F6BC3A0A54807`
- Change: diagnostics v123 times the portable materializer's validation,
  dry-run, global clear, VM clear, and command-write intervals and counts exact
  cleared bytes. The clock callback is active only at diagnostics level one or
  higher. Serialization and synchronization policy are unchanged.
- Verification before deployment: the complete normal and ASan/UBSan host
  suites, ARM64 `/O2 /W4 /WX`, packed-store and linked-stack audits, package
  completeness, catalog coverage, and signing all passed.
- First hardware bracket: 12 scheduled Start, Search, and Control Center cycles
  completed in 23.964 seconds. It advanced 318 submits and 124 exact presents,
  or 5.17 presents/s. Total submit cost was 28.032 ms/call; materialization was
  12.918 ms/call, backing/retention 9.104 ms/call, and final synchronization
  5.440 ms/call. All 25 new preempts completed.
- Warm repeat: the same workload completed in 23.084 seconds. It advanced 412
  submits and 208 exact presents, or 9.01 presents/s. Total submit cost was
  36.443 ms/call; materialization was 17.118 ms/call, backing/retention 11.550
  ms/call, and final synchronization 6.864 ms/call. All 33 new preempts
  completed.
- Exact attribution: warm VM clear consumed 16.998 of 17.118 ms/call, or 99.30%
  of materialization. It zeroed 10.76 MB/call through the CPU's noncached
  mapping at only 632.8 MB/s. Validation, dry-run, global clear, and command
  writes together consumed 0.116 ms/call.
- Health: both brackets and the settled post-Steam sample had zero TDR recovery,
  fault report, poison, firmware-down, submit failure, and display completion
  mismatch. The settled sample had no accepted, publishing, or hardware-poll
  work left.
- Verdict: accept and keep the exact profiler and simple GPU name. Reject
  throughput. Replace the conflated CPU-noncached/GPU-uncached shared mapping
  with cached CPU access plus an exact transaction-scoped publication clean.
- Preserved evidence: `build/gputriage/submit-qpc-795/boot1/` and
  `build/gputriage/steam-tlbi-113ef/`.

## 0.1.794 - accepted: duplicate binding clears removed

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.794.0` reached
  the desktop after the required cold boot with `CM_PROB_NONE`
- KMD SHA-256:
  `FF9D7D6F5F9248191548C6BEBA35EF63EB9A01373D6D708EA88B1B2E2C8605C9`
- Honeykrisp UMD SHA-256:
  `AC95CD5800E8C28165403BCCEBF620896D8AA1C3C2677629AEB6641945240769`
- Change: the deterministic read-only materialization pass still validates all
  destinations, then one central clear establishes the zero-before-publication
  contract for every submission-lifetime binding. Render and compute no longer
  clear the same full bindings again. The queue-retained TPC remains outside
  those arrays and is cleared only when a fresh generation is allocated.
- Verification before deployment: the complete normal and ASan/UBSan host
  suites, ARM64 `/O2 /W4 /WX`, packed-store and linked-stack audits, package
  completeness, catalog coverage, and signing all passed.
- First hardware bracket: 12 scheduled Start, Search, and Control Center cycles
  completed in 23.040 seconds. It advanced 406 submits and 209 exact presents,
  or 9.07 presents/s. Total submit cost was 35.526 ms/call; materialization was
  16.428 ms/call, backing/retention 11.380 ms/call, and final synchronization
  7.114 ms/call. All 47 new preempts completed.
- Warm repeat: the same workload completed in 23.085 seconds. It advanced 397
  submits and 199 exact presents, or 8.62 presents/s. Total submit cost was
  33.856 ms/call; materialization was 15.247 ms/call, backing/retention 10.692
  ms/call, and final synchronization 7.402 ms/call. All 40 new preempts
  completed. One sample caught one publication in flight; the one-second
  settled sample had all submit, poll, scheduler-terminal, and TDR queues empty.
- Comparison: the warm repeat reduced total submit cost by 25.0% and
  materialization by 47.4% from 0.1.793. Exact presentation rate improved by
  40.9%. TDR, fault-report, poison, firmware-down, submit-failure, and display
  mismatch counters stayed zero in both brackets.
- Verdict: accept and keep the single-clear implementation. Throughput remains
  rejected. Attribute the remaining 15.247 ms materialization cost internally,
  then remove backing-pool failure churn and redundant final synchronization.
- Preserved evidence: `build/gputriage/submit-qpc-794/boot1/`.

## 0.1.793 - accepted instrumentation; throughput still rejected

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.793.0` reached
  the desktop after the required cold boot
- KMD SHA-256:
  `D9CABB14037F2076605035C1FF7D52B920ACF83004D4ECEDCA05AD89D98F6B80`
- Honeykrisp UMD SHA-256:
  `111775CEF5B37C3938673AC57390B23301F78DA9091EA6AEA76BD70B2AFDCF39`
- Change: diagnostics v122 partitions every `SubmitCommandVirtual` call into
  ten disjoint QPC intervals and separately records submit/completion
  `DeviceLock` wait and hold time plus read-retention release work. It does not
  change submission, synchronization, or completion semantics.
- Verification before deployment: normal and ASan/UBSan host suites, ARM64
  `/O2 /W4 /WX`, packed-store and linked-stack audits, package completeness,
  catalog coverage, and signing all passed.
- Hardware result: 12 scheduled Start, Search, and Control Center cycles
  completed in 22.712 seconds. The bracket advanced 370 submits and 139 exact
  presents, or 6.12 presents/s. All 43 new preempts completed; both terminal
  FIFOs ended empty; TDR, fault-report, poison, firmware-down, transport-failure,
  and kick-failure counters stayed zero.
- Submit attribution: total 45.126 ms/call. Materialization was 28.996 ms/call,
  backing/retention 10.372 ms/call, final synchronization 5.646 ms/call,
  preflight 0.836 ms/call, publication 0.151 ms/call, lock reacquisition
  0.100 ms/call, and initial lock wait 0.040 ms/call. The remaining three
  phases together were below 0.015 ms/call.
- Verdict: accept and keep the attribution instrumentation. Reject throughput.
  Remove duplicate full-binding zeroes in materialization first, then eliminate
  failed backing-pool churn and repeated clean synchronization.
- Preserved evidence: `build/gputriage/submit-qpc-793/boot1/`.

## 0.1.792 - accepted: measured scheduler-terminal lost wakes closed

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.792.0` reached
  the desktop after the required cold boot
- KMD SHA-256:
  `A1EB00F467F6AA86E108E03339F3F40C15051D70270B7EEBCB9A90469D2E4840`
- Honeykrisp UMD SHA-256:
  `68860C4D508EBF0D9103401764C84894EF4FB36DA1B589E366304AFCDF790710`
- Change: a final hardware completion publishes every newly ready PREEMPTED
  notification before its one scheduler-DPC request. The residual-DPC timer
  also queues the PASSIVE scheduler worker instead of returning early. That
  worker drains legacy terminals, services hardware and dependencies, drains
  preempts, then requests one combined DPC. `LastCompletedFenceId` is sampled
  inside the synchronized PREEMPTED callback. V121 counters measure both
  publish-before-DPC transactions and their ordering failures.
- Verification before deployment: the complete normal and ASan/UBSan host
  suites passed, including 672 completion checks. The ARM64 `/W4 /WX` build,
  packed-store, queue/TDR and linked-stack gates, catalog coverage, signature,
  and package verification passed.
- Boot control: the desktop baseline recorded 127 completed submits, 122 of
  122 exact presents, zero TDR or poison, and 11 of 11 preempts completed. Nine
  preempts used the final-completion tail. Fifty worker batches published
  legacy terminals before DPC. Both ordering-failure counters were zero and
  both terminal FIFOs were empty.
- Stress result: the same scheduled Start, Search, and Control Center workload
  that failed 0.1.790 at cycle 17 and 0.1.791 at cycle 29 ran through cycle 64
  in 196.910 seconds. All 356 preempt commands completed. The final snapshot
  had preempt and legacy depth zero, 334 completion-tail publications, zero
  ordering failures, 1,364 of 1,364 exact presents, and no TDR, poison, submit
  failure, kick failure, allocation failure, or firmware-down event.
- Verdict: accept the repair for both measured scheduler-terminal lost-wake
  paths and keep it as the default. This does not claim AGX hardware packet
  cancellation or a full admission-closed preemption transaction; implement
  those only if a later trace proves live work exceeds the scheduler deadline.
- Preserved evidence: `build/gputriage/preempt-tail-792/boot1/`.

## 0.1.791 - tracked maps accepted; scheduler preempt tail still failed

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; the first cold boot loaded
  with `CM_PROB_NONE` but displayed no frames; the requested retry reached the
  desktop and ran shell stress
- KMD SHA-256:
  `74CA58668DFA7560A297CCFBA98E9F6A5EFDF82533F24FE7EEACB86AA8E77802`
- Honeykrisp UMD SHA-256:
  `E69858BD2CBF2F2B86BAD43970EFFFC449F5266DE15FD0FC2C888E9623ACACD0`
- Honeykrisp source: `aurora/honeykrisp-windows` commit
  `bba64524945243d92e82fc1e69394aeea70a1d41`
- Change: private driver-owned CPU mappings publish one initial whole-BO
  snapshot, then exact dirty intervals for command, descriptor, shader,
  scratch, query, sparse-map and internal-pool writes. Raw Vulkan mappings and
  shared, imported or exported allocations remain conservative. The build now
  rejects a Meson directory bound to a different Mesa source worktree.
- Verification before deployment: 9,692 Honeykrisp behavioral checks passed
  normally and under ASan/UBSan, both Windows ABI gates passed, the complete
  WDDM normal and sanitizer suites passed, and the ARM64 ICD, `/W4 /WX` KMD,
  packed-store, stack, signing, catalog and package gates passed. The packaged
  DLL was proved to contain the new tracked-map symbol and the manifest named
  the exact pushed commit.
- Boot failure: the first matching v120 capture had `SubmitCommand calls=0`,
  so Honeykrisp never submitted work and the tracked-map change did not
  execute. Boot CDD completed 32 of 32 copies and the display path completed
  34 of 34 presents exactly. dxgkrnl issued one preempt request; deferred
  preempt publication reported success, but one legacy scheduler completion
  remained at fence 33. TDR recovery then failed at ASC restart stage 21 with
  `0xc0000483`, latched paging/completion/mailbox poison, and recorded five
  firmware-down sites. There was no live GPU work at the recovery census.
- Retry control: boot two reached the desktop. Its baseline recorded 151 DDI
  calls, 151 read synchronizations, 158 exact presents, 157 completions, zero
  poison or TDR, and all 14 preempt requests completed. The shell-stress
  snapshot remained healthy after 1,085 additional DDI calls and 1,014 read
  synchronizations: 629 of 629 presents completed exactly, all 163 preempt
  requests completed, and there was no submit, allocation, poison, or TDR
  failure.
- Performance result: normalized against the corresponding 0.1.790 interval,
  tracked maps cut clean ranges per synchronization from 174.87 to 26.19
  (-85.0%), clean bytes from 222.33 to 169.53 MB (-23.75%), walked pages from
  13,570 to 10,347 (-23.75%), read-sync time from 7.304 to 5.961 ms (-18.39%),
  and direct-publication time from 7.107 to 5.883 ms (-17.22%). Repeated dirty
  reuse fell from 101,475,565,568 bytes and 6,193,577 pages to zero. Total
  `SubmitCommand` time moved only from 36.53 to 35.87 ms per call (-1.81%), so
  another submit stage remains dominant.
- Later failure: the stress task passed the previous cycle-17 failure and
  reached cycle 29. It then recorded 215 preempt commands, 214 successful
  notifications, and preempt FIFO depth one at fence 215. Legacy depth was
  zero, accepted and publishing submits were zero, all 1,442 hardware
  terminals were marked, and submit and kick failures remained zero. TDR
  recovery again failed at ASC restart stage 21 and poisoned the adapter.
- Verdict: accept and retain tracked mapping as a measured performance
  optimization. Reject 0.1.791 as a stability completion. The first boot and
  later stress failure are the legacy-tail and preempt-tail variants of the
  scheduler-terminal handoff defect.
- Preserved evidence: `build/gputriage/tracked-maps-791/boot{1,2}/`.

## 0.1.790 - rejected: Windows 7 policy still called the broken preempt DDI

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; driver `0.1.790.0` reached
  the desktop after a cold boot, then failed during shell stress
- KMD SHA-256:
  `47A5910B20495E2819BADEE3A4164C2CE50E74B80D40B7BDEE96EA9FC0B0ED12`
- Honeykrisp UMD SHA-256:
  `78430029925BF9B5B0A8B85F887AD4931E29F07C9984A9E090AEA743F177A82D`
- Change: set `SchedulingCaps.PreemptionAware=0`, retain
  `MultiEngineAware=1`, and leave graphics and compute preemption granularity
  at `NONE`. This truthfully selects the Windows 7 scheduling policy while the
  driver lacks an AGX hardware stop or cancel operation. The 0.1.789 single
  synchronization boundary remains enabled.
- Verification before deployment: the complete normal and sanitizer host
  suites passed. The ARM64 `/W4 /WX` build, packed-store codegen, linked-stack,
  catalog coverage, signature, and package verification gates passed.
- Cold-boot control: the desktop came up and the first v120 probe recorded 171
  completed submits, 166 exact presents and completions, and zero TDR, poison,
  firmware-down, submit failure, kick failure, or compositor fault. Windows
  had already called `PreemptCommand` 13 times. All 13 reached the natural
  global-drain notification before the scheduler deadline.
- Stress test: an interactive scheduled task repeatedly opened and closed
  Start, Search, and Control Center. At cycle 17, the probe recorded 122
  preempt requests, 121 deferred notifications, FIFO depth one, and pending
  preemption fence 122. The last request entered with two accepted submissions
  and could not report an immediate terminal.
- Failure: TDR recovery failed at ASC restart stage 21 with `0xc0000483`.
  Paging, completion, and mailbox poison latched, `FIRMWARE_DOWN` reached five,
  and DWM faulted once with `0xc00001ad` in `udwm.dll` before restarting. All
  549 presents had exact completions and no flip was pending. There were no
  submit or kick failures.
- Confirmed defect: the Windows 7 scheduler policy may still issue preempt requests.
  `AgxwPreemptCommand` queues only the preemption fence ID and reports it after
  the whole adapter becomes idle. It neither preempts hardware nor records the
  scheduler submission boundary covered by the request. Later accepted work
  can therefore extend an older request beyond the preemption deadline. This
  capture does not distinguish that case from covered work that itself exceeded
  the deadline.
- Verdict: reject 0.1.790 as a stability fix and keep building on it. The next
  version must bind each preemption request to an exact completed scheduler
  fence boundary, retain node and engine identity, and keep the request owned
  until dxgkrnl consumes its DPC. Never report a preempted terminal while AGX
  can still DMA into the covered allocations.
- Preserved evidence: `build/gputriage/preempt-cap-790/boot1/`.

## 0.1.789 - rejected boot; single synchronization boundary proved

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; driver `0.1.789.0` reached
  LogonUI after a cold boot, then the spinner and display stopped
- KMD SHA-256:
  `11B6058C5158B92B94EB5A95EDAC0B22A515AD032703E49E12B7D0264548748D`
- Honeykrisp UMD SHA-256:
  `D29F57194F3922A9BC7C21A79293F6458461B8D700D1A10DFBC558475B8852B8`
- Change: remove the duplicate broad input synchronization from gated submits.
  Retention and mapping validation still cover the only `DeviceLock` drop.
  Declared, plan, compute executable, and render metadata inputs now share one
  final synchronization boundary and one direct-flush publisher immediately
  before materialization. Mapping failure replays every already-staged PFN
  through the exact physical flush path instead of dropping the staged prefix.
- Execution proof: 34 successful real submits produced exactly 34 broad read
  synchronizations. They declared 4,321,230,848 bytes and 263,747 pages. The
  direct publisher flushed 279,334 pages in 564 runs with zero fallback. There
  were zero submit DDI failures and zero kick failures or timeouts. This proves
  the duplicate pre-gate pass was removed, but the frozen LogonUI boot blocked
  the planned Start workload and any throughput comparison.
- Failure: dxgkrnl issued three preempt requests while one submission was
  accepted. No request could complete immediately. The software DDI cannot
  preempt AGX and waited for natural global drain. All three requests later
  completed through the deferred path, every AGX pipe reached matching
  submitted and completed progress, the outstanding fence census was empty,
  and the firmware reported no timeout event. TDR had already started.
- Recovery result: Reset waited for a firmware halt that had never been
  requested, then failed at ASC restart stage 21 with `0xc0000483`. Paging,
  completion, and mailbox poison latched and `FIRMWARE_DOWN` reached five. DWM
  faulted with `0xc00001ad` in `udwm.dll` and Explorer faulted in
  `dxvk_d3d11.dll`. Windows still had about 9.7 GiB free and only 3.8 GiB
  committed. The three backing-pool failures were recoverable carveout misses,
  and no allocation, queue, or submit failure latched. The capture rules out
  global or backing-pool exhaustion, but does not order the first preempt
  against the DWM exception.
- Root cause: the driver advertises `SchedulingCaps.PreemptionAware=1` while
  reporting graphics and compute preemption granularities as `NONE`. The
  Windows 8 scheduler therefore requires a preemption DDI that this hardware
  path cannot honor. Asahi only halts firmware after a real firmware timeout;
  it does not synthesize host preemption by draining all work.
- Verdict: reject this boot as a stable or performance result. Keep the single
  synchronization boundary. The next version must advertise
  `PreemptionAware=0`, retain `MultiEngineAware=1`, and leave both granularities
  at `NONE`, then pass repeated cold-boot LogonUI and shell tests before memory
  optimization continues.
- Preserved evidence: `build/gputriage/single-sync-789/boot1/` and
  `build/gputriage/logs-20260822-175857-789-logon-hang/`.

## 0.1.788 - accepted partial optimization; extended Search test failed

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; running driver
  `0.1.788.0`; devnode `CM_PROB_NONE`; service running after cold boot
- KMD SHA-256:
  `1A5F9711DD83B20B3334CEEA4E49EC63DB10096ED4B8900A3602754F82169C76`
- Honeykrisp UMD SHA-256:
  `7786C647FD988520283DC0C3D27E3D94F4207C385BABCD60455004B66B7E9767`
- Honeykrisp source: `aurora/honeykrisp-windows` commit
  `a489281beee68e16553da439ab4a74069675a617`
- Change: preserve the v5 lifetime/clean-set split, restore whole-BO dirty
  ownership before a cached persistent mapping is reused, and serialize dirty
  detach through `SubmitCommand` acceptance across contexts. Complete read
  sets above 256 disjoint BOs bridge the smallest legal VA gaps without
  crossing the protected firmware carveout. KMD advisory walks skip those
  unmapped guards. The same package removes redundant zeroing of the roughly
  262 KiB submit backing and keeps normal level-1 diagnostics in memory rather
  than writing the registry.
- Verification before deployment: WDDM host tests passed normally and under
  ASan/UBSan; the ARM64 `/W4 /WX` build, codegen, linked-stack and package
  verification gates passed; Honeykrisp's 9,621-check core, scanout tests,
  ASan/UBSan pass, and ARM64/x64 D3DKMT ABI conformance passed.
- Test: 15 scheduled Start-menu Ctrl+Esc cycles completed in 17.215 seconds.
  The bracket recorded 276 submits and 127 exact presents/completions: 2.17
  submits per present and 7.38 presents per second. The 0.1.786 comparison was
  4.24 submits per present and 0.82 presents per second.
- Remaining cost: the Start bracket still declared 103,225,344,000 read bytes,
  traversed 6,300,375 read pages, and synchronized 1,017,900 pages through
  shadow backing. Submit CPU time was 9.170 seconds total, or 33.22 ms per
  submit. Even a 30-second idle bracket spent 265.25 ms in nine submits and
  declared 1,358,954,496 bytes. Persistent internal mappings are still being
  treated as whole-BO conservative and defeat the precise intervals.
- Stability result: the final probe had 742 completed submits, 405 submitted
  and completed presents, zero paging/completion/mailbox poison, zero TDR
  attempts or GPU fault reports, zero firmware-down events, zero submit DDI
  failures, and no DWM/LogonUI fault this boot. A second 15-cycle Start run
  completed in 17.590 seconds; the complete driver-key value hash remained
  byte-identical across it, proving level-1 success traffic no longer persists
  registry records.
- Extended stability result: a later Search dwell froze visibly and did not
  recover after Escape. At capture, all 931 submitted presents had exact
  completions and no flip was pending, but the GPU had entered paging,
  completion, and mailbox poison after one failed TDR recovery at ASC firmware
  restart stage 21 (`0xc0000483`). `FIRMWARE_DOWN` reached five and DWM faulted
  with `0xc00001ad` in `udwm.dll` before restarting. This is not evidence of a
  dropped scanout completion; it rejects any claim that 0.1.788 is fully
  stable under extended shell use.
- Verdict: keep 0.1.788 as the default forward path. It fixes 0.1.787's
  correctness regression and materially improves shell cadence, but 7.38 Hz
  is not the 60 Hz goal. The next iteration must replace conservative internal
  mappings with tracked exact CPU-write ownership, provision ordinary fallback
  shadows sparsely, and collapse KMD read retention from per-shadow-page to
  per-allocation ownership.
- Preserved evidence: `build/gputriage/precise-788/boot1/`.

## 0.1.787 - rejected: cached BO reuse lost CPU-dirty ownership

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem306.inf`; running driver
  `0.1.787.0`; devnode `CM_PROB_NONE`; service running after cold boot
- KMD SHA-256:
  `16D0B9E0C184900FECF68FE62BEDB9AD6AA755AEBED574167850EB465C041FF2`
- Honeykrisp UMD SHA-256:
  `0F563A4DB9897D02CEDA507E094F9934382F6DDCE3ED1F8F4FF13104696C8CF3`
- Change: submit-private v5 separates the complete GPU-VA lifetime-retention
  vector from the CPU-dirty clean vector. Dirty intervals detach atomically,
  restore when `SubmitCommand` is rejected, and commit when dxgkrnl accepts
  the command. Raw application mappings and external sharing stay whole-BO
  conservative.
- Hardware result: the logon spinner advanced briefly and then the physical
  display froze. DWM faulted once with `0xc00001ad` in `udwm.dll` and restarted.
  The first diagnostics capture had already latched paging poison, completion
  poison, mailbox poison, one failed TDR recovery at stage 21 with
  `0xc0000483`, and five firmware-down transitions. A bracketed 30-second idle
  window changed no counter, confirming that the displayed freeze represented
  a stopped rendering pipeline rather than merely low cadence.
- Memory result before the freeze: 31 measured submits declared 7,038,124,032
  clean bytes and copied 1,379,762,176 shadow bytes. This did not demonstrate a
  performance win and remained far too conservative.
- Root cause in this exact build: `agx_bo_unreference` discarded dirty and
  conservative state when a BO entered Honeykrisp's cache. Reuse established a
  new identity but retained the existing CPU mapping. Because the map path only
  marks a BO dirty when it creates a mapping, legal writes through that reused
  persistent pointer were omitted from the v5 clean set. Stale command,
  descriptor, or upload data could therefore reach the GPU.
- Additional defect found before the next build: the every-live-VA retention
  census has a hard 256-range ceiling while the allocator intentionally leaves
  guard gaps, so the 257th live BO would fail every later submit. This boot had
  111 live allocations and did not hit that ceiling, but the contract is not
  scalable enough to keep.
- Verdict: reject 0.1.787 as a working optimization, preserve and publish the
  negative result, and build 0.1.788 on top. Re-mark cached persistent mappings
  conservative on every logical BO reuse and replace the fixed retention
  vector with a bounded representation that cannot fail at 257 live BOs.
- Preserved evidence: `build/gputriage/precise-787/boot1/`.

## 0.1.786 - accepted optimization: Windows command batching is default

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; running driver
  `0.1.786.0`; DWM and Explorer alive after cold boot
- KMD SHA-256:
  `27429D558D37F7D89C8E26580DC667A14439C4796B688F3BF60307C26F9ED81D`
- Honeykrisp UMD SHA-256:
  `2BB6DCE3B22ABC281F375973E59C99CDFB058885FE497093D579D0559A01DEC4`
- Change: make Honeykrisp batch up to 64 firmware commands into one Windows
  D3DKMT submission by default. The Linux behavior is unchanged. Build directly
  from Mesa branch `aurora/honeykrisp-windows`, with the historical patch stack
  retained only as a reproducibility fallback.
- Test: 15 scheduled Start-menu Ctrl+Esc cycles completed in 20.674 seconds.
  The diagnostic bracket recorded 72 submits, 17 presents, 70 read-sync calls,
  62 retain/finalize operations, 26,942,872 submit ticks, 4,852,482 read-sync
  ticks, and 248,719 retain ticks at 24 MHz.
- Performance result: 4.24 submits per present versus about 13 in the 0.1.785
  Start baseline. Submit CPU time remained 1.123 seconds total, 15.59 ms per
  submit, and visible cadence remained only 0.82 presents per second.
- Allocation result: the same window added 779 backing-pool failures, 481
  allocations, and 285,474,816 shadow-in bytes, with heavy destroy/free churn.
  This is now the dominant evidence for the next memory-management iteration.
- Stability result: no TDR, GPU fault, mailbox failure, overflow, poison, or
  retry-arm counter changed. The shell remains visually slow and can freeze
  while a flyout is open.
- Verdict: keep batching as the permanent Windows default. It removes most
  artificial submit amplification without introducing an observed correctness
  regression. Do not call 60 Hz solved; allocation, cache-publication, and
  synchronization costs still prevent usable cadence.

## 0.1.783 - rejected: DCP ownership fixed, application ring overflowed

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem346.inf`; running driver
  `0.1.783.0`; diagnostics v118, 11352 bytes
- KMD SHA-256:
  `5749A6AC2E9F741B3771FFF37D7F2EC5F6A9AFE5A9D5E0550136AC34B1BDFBA2`
- Userspace isolation: Triton, DXVK D3D11/DXGI, Honeykrisp, and the Vulkan ICD
  JSON match the preserved 0.1.778 package byte-for-byte.
- Change: serialize all top-level DCP transactions before any shared A407/A408
  context or token write; retain exact host-token ownership through D589/D592
  retirement; close ISR, DPC, interface, scanout, cursor, power, and transport
  lifetimes before releasing resources; and advertise direct scanout only
  after current-epoch D589 completion proof.
- DCP result: the passive boot completed two serialized probe/brightness
  transactions at depth zero. `overlap=0`, `context_overwrite=0`, and
  `token_overwrite=0`; A407 was 2 pushes and 2 callbacks; A408 was 2 pushes and
  2 accepted replies. Both D589 messages were length 0x6f0, matched SwapCore,
  reached the notifier, and mapped to their exact host token. The current-epoch
  D589 proof selected completion source 1.
- GPU failure: the mailbox worker received 1,226 messages before draining its
  1,024-entry application ring. It deferred exactly 1,024 idle doorbells, then
  `AgxwApplicationRingPush` failed and latched `mailbox_overflow=1`,
  `mailbox_poisoned=1`, and `FIRMWARE_DOWN count=1 first_site=140`.
  `CREATE_ALLOC_ENTRY_REASON=0x10` then rejected all work because firmware was
  down. There were no accepted allocations, submissions, scanout maps, or
  presents, and a 20-second passive interval showed no progress.
- Stability result: DWM remained alive and there was no TDR, compositor fault,
  or current-boot system error, but the desktop was unusable and the captured
  framebuffer was black. No Start, Search, Control Center, Edge, or other
  interactive workload was launched.
- Verdict: reject 0.1.783 as a release. Accept the clean nonzero DCP counters as
  evidence that the ownership fix executed. The next isolated version must
  keep that fix and add lossless application-ring backpressure before the raw
  transport loop consumes a message it cannot retain. A temporary drain-owner
  collision must retry without dropping or poisoning the current message.
- Preserved evidence: `build/gputriage/ownership-783/boot1/passive/` and
  `build/gputriage/logs-20260822-125302-ownership-783-boot1-rejected/`.

## 0.1.782 - rejected: passive boot proves shared DCP transaction corruption

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem348.inf`; running driver
  `0.1.782.0`; diagnostics v118, 11352 bytes
- KMD SHA-256:
  `9017C95E1AE7A827046D469EDABFFE8E686CA3DC65CB5BD218804AA2E22FD019`
- Userspace isolation: Triton, DXVK D3D11/DXGI, Honeykrisp, and the Vulkan ICD
  JSON match the preserved 0.1.778 package byte-for-byte.
- Change: observation only. v118 traces raw D589 receipt, SwapCore tracking,
  platform notification, token translation, the AppleDisplay event boundary,
  KMD completion correlation, pending presents, flip slots, worker stops,
  SetAddress acceptance, and ordered visibility. It changes no timeout, queue
  depth, ownership rule, capability, or presentation policy.
- Passive control: no Start, Search, Control Center, Edge, or other interactive
  workload was launched. The first matched diagnostic query found scanout
  already stopped at 11 submitted presents and 10 completions. Pending token 13
  held generation 11, and all eight later flip slots were busy and ready.
- Root-cause evidence: AppleDisplay had submitted 15 A407 transactions from one
  probe, three brightness operations, and eleven V3 presents. Three independent
  top-level transactions overlapped, all three overwrote the shared submission
  context and token pair, and one overwrite occurred while SwapCore still
  reported the prior swap pending. The first exact collision was brightness
  serial 12 followed by V3 serial 13 at command depth 1, with prior host token
  12 mapped to DCP id 26. Both pushes returned success.
- Delivery evidence: every raw D589 that arrived was intact and delivered:
  `raw=11`, all at the 0x6f0 m1n1 length, `tracker=11/0`,
  `notify=11/11/0`, `token_map=11/0`, and `event_enqueue=11` with no drop.
  The gap is earlier. A407 shows 15 successful pushes but only 13 callbacks;
  A408 shows 13 pushes but only 11 accepted replies.
- Stability result: a later no-input query still read 11 presents and 10
  completions with the same pending generation and eight queued slots. During
  that passive interval the driver poisoned, completion poison latched, one TDR
  recovery failed at stage 21 with `0xc0000483`, `FIRMWARE_DOWN` reached five,
  and DWM faulted once with `0xc00001ad` in `udwm.dll` before restarting.
- Verdict: reject 0.1.782 as a release, but accept its diagnosis. The next
  isolated version must serialize independent top-level DCP transactions before
  any shared context or token write and preserve per-swap identity until exact
  D589 retirement. Do not mix visibility behavior or memory architecture work
  into that fix.
- Preserved evidence: `build/gputriage/completion-782/boot1/` and
  `build/gputriage/logs-20260822-085857-completion-782-boot1/`.

## 0.1.781 - rejected: Search poisoned the GPU after branch proof

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked package `oem346.inf`; running driver
  `0.1.781.0`; diagnostics v117, 10392 bytes
- KMD SHA-256:
  `3FEE6977F7BD12CB466D3FFBE8DD974D426D9B8056349132C20B663D112837B8`
- Userspace isolation: Triton, DXVK D3D11/DXGI, Honeykrisp, and the Vulkan ICD
  JSON match the preserved 0.1.778 package byte-for-byte.
- Change: keep the 0.1.780 occluded-flip ownership correction and add exact
  counters for immediate retirement, deferred retry, and helper-acquired
  reference disposition.
- Cold-boot control: boot 1 lost a display completion before workload
  (`presents=11/11`, `completions=10`) and never reached the changed branch.
  Boot 2 started healthy at `106/106` presents and 106 completions, with source
  visibility on and no TDR, fault, or poison.
- Start result: 30 cycles plus one closing toggle completed with task result 0.
  Scanout advanced to `258/258` presents and 258 completions. TDR, fault,
  poison, and every occluded counter remained zero.
- Search result: a Search-only interactive run entered the immediate-retire
  branch once. The branch and reference-disposition counters balanced exactly:
  `seen=1=immediate+defer=1+0`, `defer=0=success+failure`, and
  `retry_ref=0=released+transferred`. This proves the changed immediate path
  executed without transferring a retry reference.
- Stability failure: the Search run caused one TDR attempt, two reset fault
  reports, `poison=1`, `completion_poison=1`, five `FIRMWARE_DOWN` observations,
  and a DWM restart. Recovery stopped at stage 21 with `0xc0000483`. There was
  no new minidump. The run was wall-clock bounded to 120 seconds, but the
  harness failed to report its exact completed-cycle count, so it is not a
  throughput measurement.
- Verdict: reject 0.1.781. The ownership branch is proved, but this build is not
  stable. Do not run Control Center in the poisoned boot. The next isolated
  version must add DCP-to-KMD completion and visibility instrumentation only.
- Preserved evidence: `build/gputriage/occlusion-781/` for boot 1 and
  `build/gputriage/ownership-781/` for boot 2.

## 0.1.780 - rejected: changed ownership branch was not observable

- Date: 2026-08-22
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole ranked AppleAgxWddm package; devnode `CM_PROB_NONE`;
  running driver `0.1.780.0`
- KMD SHA-256:
  `E7A858DCF3D36AF627CE7A43BC6822B56548705C77DA442DE8576624A0A17425`
- Userspace isolation: `AuroraD3D11Triton.dll`, DXVK D3D11/DXGI,
  Honeykrisp, and the Vulkan ICD JSON match the preserved 0.1.778 package
  byte-for-byte. The first 0.1.779 package was rejected before its workload
  because a rebuilt Honeykrisp binary did not match that baseline.
- Candidate fix: an immediately retired occluded flip no longer transfers its FIFO
  allocation reference into a slot that is then cleared without a matching
  dereference. Only a generation that truly needs a later retry transfers a
  reference. A helper-acquired retry reference is also released when surface
  validation fails.
- Test: cold boot, then separate interactive scheduled tasks exercised 30
  Start cycles, 30 Search cycles, and 30 Control Center cycles. Each task
  completed 30/30 with `LastTaskResult=0`. A second warm 30-cycle Start run
  separated first-use resource creation from repeat behavior. Every phase was
  bracketed with matching v116 diagnostics, followed by a ten-second drain;
  a 30-second idle control established background churn.
- Smoke result: the warm Start run had `allocations 1382 -> 1374` and
  `leased_pages 15843 -> 15843` immediately. After drain, backing leases
  returned exactly to the pre-run value (`549 -> 549`) and leased pages fell
  to 11487. Destruction stayed balanced for the entire boot:
  `destroy_calls - freed = 1`, with `pending=1` unchanged. The idle control
  changed neither live allocations nor backing-pool ownership.
- Stability result: zero TDR recovery attempts, GPU fault reports, completion
  poison, scanout poison, uncertain completions, abandoned flips, bugchecks,
  or new minidumps after 120 total flyout cycles.
- Remaining failure: this does not fix the flyout freeze. The first source-hide
  transition left physical scanout at `presents=11/11`, `completions=10`, with
  `source_visible=0`, while GPU submissions and DWM CPU time continued. The
  next isolated build must instrument the source-visibility and occluded-flip
  state machine before changing its behavior.
- Rejection reason: `DISPLAY_SCANOUT`, `DISPLAY_FLIP`, and completion counters
  were already stuck before the first workload and never advanced afterward.
  The v116 record did not expose the changed occluded-retirement branch or its
  display-allocation reference, so general allocation and backing-pool
  stability cannot prove the fix executed. 0.1.781 adds branch-specific
  counters and must show a nonzero changed-path count before acceptance.
- Preserved evidence: `build/gputriage/ownership-780/`.

## 0.1.688 — rejected: recursive MSAA capability query

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole AppleAgxWddm package, devnode `CM_PROB_NONE`
- KMD SHA-256: `C88AAE83E0D5FFC863DF69AD83269E9FBD0DB52930B6E9C0F6D6BFDA65F99E71`
- Triton SHA-256: `12C28ABEBD9CA437773D5113CE498ABD69C375ABA65FBA60A3A4EA4A5CFE944C`
- Guest log epoch: `bf7a1a2e-5d3f-4dbc-b961-1fa4906c9da1`
- Baseline health: DWM responding; no TDR, poison, or bugcheck; four KMD
  submissions and one complete scanout after startup.
- Test: the ARM64 `d3d11-format-probe.exe` was run once with a 30-second bound
  and once with a 60-second bound, using a fresh explicit
  `C:\aurora\logs\probe688-triton.log`. Both runs timed out and were killed.
  The second run advanced only through formats 1 and 2.
- Root cause: Triton's outer D3D device finalization recursively called the
  nested device's `CheckMultisampleQualityLevels`; the first exact 4x query
  took roughly one minute. This design was rejected before launching Edge.
- Preserved host evidence:
  `build/gputriage/edge-0.1.688/probe-bounded.txt` and
  `build/gputriage/edge-0.1.688/probe-timeout-state.txt`.

## 0.1.689 — rejected: device finalization still stalls after format 2

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem281.inf`; devnode `CM_PROB_NONE`; DWM
  responding
- KMD SHA-256: `CD279650147ED69CD0BCBC7529A0D13B22520D9D56C73B245F818D081D86BB2E`
- Triton SHA-256: `1571927E598FFA5D03AA5A6E37216856AFA3096215E6279B1317F6B582D5BDB6`
- Honeykrisp SHA-256:
  `144FF88086AA3D3A6E26BEF6FD19DA274ABBFD3096EAB5386A0776449FF78C53`
- Guest log epoch: `4618bbeb-69ac-46bc-bc4e-b71d927ec43e`
- Baseline health: diagnostics v101 matched; zero TDR, poison, allocation
  failure, submit failure, or outstanding fence; initial scanout completed.
- Test: the expanded ARM64 format probe ran in the interactive session with
  a dedicated fresh Triton log and a 30-second execution bound. The nested
  FL11.1 device was created, formats 1 and 2 returned translated masks, and
  then device finalization stopped making observable progress. The task was
  terminated at the bound; Edge was not launched.
- Conclusion: removing recursive multisample queries fixed the known 0.1.688
  defect but did not close the device-finalization stall. The next iteration
  must bracket the host format/support2 and DDI multisample entry/exit seams;
  it must not add another broad logging block.
- Preserved host evidence:
  `build/gputriage/edge-0.1.689-format-probe.txt`,
  `build/gputriage/edge-0.1.689-fresh-logs.txt`, and
  `build/gputriage/live689-initial-diag.txt`.

## 0.1.690 — rejected: pre-submit timeline wait during device finalization

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem283.inf`; devnode `CM_PROB_NONE`; guest log
  epoch `daa17f29-1503-4ac0-811d-390860c2ef48`
- KMD SHA-256: `BB21D0D7A7B1CBA3C9FEB9527FF4C9548CE7C8514488A534325532F76269251A`
- Triton SHA-256: `0D0E9A45E321681B923545287BD3CC43F2B3FD4031B4F628C749B3C4B42D146B`
- Honeykrisp SHA-256:
  `B0600D3C19F11726D884EFF4EFF3B941710CE0BED127D5D95E7B03CB9A98C63F`
- Baseline health: diagnostics v101 matched; KMD reported zero TDR, poison,
  submission failure, or outstanding fence. Five prior submissions completed.
- Test: the bounded ARM64 format probe reached format 2 and returned exact 2x
  quality `1`, then made no further Triton call. A ProcDump minidump placed its
  main thread in Honeykrisp `impl_wait_from_cpu` while DXVK's submission worker
  was alive and waiting on an empty queue. A second bounded run with only
  `HONEYKRISP_VA_LOG=1` created the device's synchronization objects but issued
  no process-local `QUEUE SUBMIT` before blocking.
- Conclusion: the first proven broken link is a synchronous timeline wait
  before the matching command reaches Honeykrisp's queue. This rules out the
  format/MSAA callback body, KMD execution, firmware completion, and a sleeping
  DXVK submission worker as the initiating fault. The next iteration must log
  the exact CPU-wait object/value and its producer; it must not change display,
  CDD, or MSAA behavior.
- Preserved host evidence: `build/gputriage/probe690-stall.dmp`,
  `build/gputriage/probe690-stall-lldb.txt`,
  `build/gputriage/edge-0.1.690-probe-stage.txt`,
  `build/gputriage/edge-0.1.690-va-log.txt`, and
  `build/gputriage/live690-post-stall-diag.txt`.

## 0.1.691 — rejected: binary QueueWaitIdle output signalled as timeline 0

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem284.inf`; devnode `CM_PROB_NONE`; guest log
  epoch `24e86af3-6a56-4bcf-9e74-5a1eea9b08ae`
- KMD SHA-256: `303E3E73142DCC2D298833ACC6CAC29C8837BB2E2FA25C2D3F66599B6F8576CF`
- Triton SHA-256: `6BCB018A8E4B3DF1DC7DA8BC7C6F8B3D7C2753465CB86C74C5A45D011A9011CE`
- Honeykrisp SHA-256:
  `4D8FEB78DD55DA4A4513B1754CEA6FF67D786416C710058BEBFBD244639D151F`
- Test: one interactive format probe ran for 15 seconds with only the bounded
  DIAG=2 bridge trace enabled. After format 2 returned 2x quality `1`, the
  trace created sync `0x40001740` at value 0, issued a CPU signal of value 0,
  then blocked waiting for value 1. No queue submission or sync-gap file was
  produced. The process was terminated after evidence collection.
- Root cause: Mesa common `vkQueueWaitIdle` creates a temporary binary sync,
  queues a signal with API value 0, then waits for the binary signalled epoch.
  Honeykrisp's Windows signal-only fast path incorrectly called
  `timeline_signal(..., 0)` for every output. That is a no-op on the monitored
  fence; the subsequent binary wait correctly translates to epoch 1 and can
  never complete. This teardown deadlock masked the original nested-device
  finalization result.
- Required correction: retain timeline signaling for timeline outputs, but
  invoke the sync provider's binary `signal` operation for binary outputs.
  The next hardware gate must first prove `vkQueueWaitIdle` completes, then
  record whether outer D3D11 finalization succeeds or returns a bounded error.
- Preserved host evidence: `build/gputriage/probe691-honeykrisp-va.log`,
  `build/gputriage/probe691-triton.log`,
  `build/gputriage/probe691-output.txt`, and
  `build/gputriage/probe691-sync-gap.txt`.

## 0.1.692 — rejected: binary wait fixed; D3D11 rejects first positive MSAA result

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem289.inf`; devnode `CM_PROB_NONE`; guest log
  epoch `ce4219fe-356f-4ee9-898b-f497745b927f`
- KMD SHA-256: `70463A71F72E5E6C1F3DC531BFA7D7A4C39E10CC01F5D649888845786C9851B0`
- Triton SHA-256: `E5304150B8D0E519F3096BAFEF7FBE8527A6FDE23A5B2D70F7374CB3F2E1341E`
- Honeykrisp SHA-256:
  `0F0B0856EE5578960134BC5BB077A2FA63108FCE86D70BA3E8C41AE28D75888D`
- Test: one interactive format probe ran with a fresh explicit Triton log and
  the bounded bridge synchronization trace. It exited without a timeout or
  manual termination and returned `DXGI_ERROR_DRIVER_INTERNAL_ERROR`
  (`0x887a0020`) from `D3D11CreateDevice`.
- Proven correction: both temporary binary synchronization objects used by
  `vkQueueWaitIdle` were signalled to epoch 1 and destroyed immediately. The
  0.1.690/0.1.691 device-teardown deadlock is closed.
- Remaining failure: the nested FL11.1 device finalized through format 1; for
  format 2 Triton returned DDI support `0x0002471f` and exact 2x quality `1`.
  Windows then destroyed the nested device and rejected the outer device
  before any resource, submission, present, CDD, or display operation. The
  first remaining broken link is therefore the D3D11 format/MSAA capability
  contract, not GPU execution or scanout.
- Preserved host evidence: `build/gputriage/probe692-output.txt`,
  `build/gputriage/probe692-exit.txt`,
  `build/gputriage/probe692-triton.log`, and
  `build/gputriage/probe692-honeykrisp-va.log`.

## 0.1.693 — rejected: first color cast family fixed; next depth family splits

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem292.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; guest log epoch `ce8779fb-6a42-49f9-96ae-b60e7b94ca20`
- KMD SHA-256: `D6136199B77FF4B93CEEB73FA58EA20BB81248209563F8702181BDCB577DE3F8`
- Triton SHA-256: `86EBC99C27BCD0A5B3D521099C03F834EFF8E1BAE5856FC1282BC6C02C946D22`
- Honeykrisp SHA-256:
  `D8632C09DDEEA751D9EC46EFC8655E2DC87C012CB4CEFF9F9E14A62457915D04`
- Deployment precondition: 0.1.692 stopped through the production devnode path
  in 143 ms, DWM remained responsive, and 0.1.693 installed without a no-GPU
  intermediate boot. The subsequent cold boot loaded 0.1.693 directly.
- Test: one interactive format probe exited normally with
  `DXGI_ERROR_DRIVER_INTERNAL_ERROR` (`0x887a0020`); no timeout or manual
  termination was needed and all Honeykrisp synchronization objects were
  destroyed cleanly.
- Proven correction: format 1 (`R32G32B32A32_TYPELESS`) and format 2
  (`R32G32B32A32_FLOAT`) both returned DDI support `0x0002471f` and matching
  2x/4x quality `1`. Windows advanced through formats 3-19, closing the
  0.1.692 rejection at the first typed child.
- Remaining failure: Honeykrisp reports one public depth-resource capability
  tuple for formats 19-22. Triton returned format 19 support `0x00004011`,
  then added only DDI MSAA-target bit 8 for typed depth format 20
  (`0x00004019`). Windows rejected at that next resource-family split before
  reaching any resource, submission, presentation, CDD, or display operation.
- Preserved host evidence: `build/gputriage/probe693-output.txt`,
  `build/gputriage/probe693-exit.txt`,
  `build/gputriage/probe693-triton.log`, and
  `build/gputriage/probe693-honeykrisp-va.log`.

## 0.1.694 — rejected: depth parent/target fixed; read-only view over-advertised

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem294.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; guest log epoch `178a9c89-48d9-4ac9-8710-73ef3376911e`
- KMD SHA-256: `524FADDF013EE0490DDB6CCB8C41AC5F247E4ECB13D918C0F2CB54D3D86B5A6F`
- Triton SHA-256: `0F45CBE9982F2500E54D1609D01DC038F6AD9CC079593593CC88D3BBB7371D77`
- Honeykrisp SHA-256:
  `9967C29903C2193F9C230C18FBB613505F799C1B45CD681689377BCE844B94AF`
- Deployment precondition: 0.1.693 stopped successfully through the production
  devnode path, DWM remained responsive, and 0.1.694 installed without a
  no-GPU intermediate boot. The subsequent cold boot loaded 0.1.694 directly.
- Test: one interactive format probe exited normally with
  `DXGI_ERROR_DRIVER_INTERNAL_ERROR` (`0x887a0020`); no timeout or manual
  termination was needed.
- Proven correction: formats 19 (`R32G8X24_TYPELESS`) and 20
  (`D32_FLOAT_S8X24_UINT`) both returned DDI support `0x00004019`. Windows
  advanced through both, closing the 0.1.693 parent/typed-depth split.
- Remaining failure: format 21 (`R32_FLOAT_X8X24_TYPELESS`) also returned
  `0x00004019`, and Windows destroyed the device immediately after that query.
  The live boundary therefore requires MSAA consistency on the resource parent
  and typed depth target while excluding the read-only depth/stencil view
  spellings. No resource, submission, presentation, CDD, or display operation
  was reached.
- Preserved host evidence: `build/gputriage/probe694-output.txt`,
  `build/gputriage/probe694-exit.txt`, and
  `build/gputriage/probe694-triton.log`.

## 0.1.695 — D3D11 finalization fixed; capability-probe teardown can trigger TDR

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem295.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; guest log epoch `2dfbada0-3674-4978-baf7-e324df2edcc9`
- KMD SHA-256: `1500668B595BBC6D9BF3DBDCA93B052660163D7E4568F0FE1D4CFAC60978FBAC`
- Triton SHA-256: `F87DCDB99687F30471CF23DB34600F304ABBF812DB0E7D1F985F490BF72CC63A`
- Honeykrisp SHA-256:
  `265A0CB68D798773394B1E3F6D96B02A35B1E48B21139955741130FA685D0A8F`
- Deployment precondition: 0.1.694 stopped successfully through the production
  devnode path, DWM remained responsive, and 0.1.695 installed without a
  no-GPU intermediate boot. The subsequent cold boot loaded 0.1.695 directly.
- Proven correction: the interactive format probe returned `S_OK` from
  `D3D11CreateDevice` at feature level 11.1. Formats 19/20 kept 2x and 4x
  quality `1`, formats 21/22 correctly returned zero multisample quality, and
  the probe created an RGBA typeless texture plus SRV and RTV. It exited zero
  with balanced Honeykrisp context/synchronization teardown.
- Broader desktop result: KMD recorded 431 accepted submissions, 109 fullscreen
  renders, 50 direct flips, and 99 completed DCP presents. The live scanout was
  fully nonzero (`1450/1450` pages), with no create-allocation or KICK failure.
- First-run failure: after the interactive capability probe exited, Windows
  invoked TDR once. The retained firmware restart failed at stage 21 with
  `STATUS_DEVICE_HARDWARE_ERROR`, leaving the adapter and completion path
  poisoned; six subsequent `D3DDDIERR_DEVICEREMOVED` records were downstream.
  The original attribution to render submission 431 was wrong: fence 533 was
  already the unified completed fence, the TDR-entry census had zero GPU,
  legacy, and preempt owners outstanding, and all 85 accepted preempts had
  terminalled. Submission 431 was only the rolling last-render snapshot.
- Same-binary control: after a clean stop/reinstall/cold boot with no capability
  probe, the compositor stayed healthy past the first run's failure window and
  through 242 seconds of uptime. It reached 683 GPU completions, 186 direct
  flips, and a fully nonzero 1450/1450-page scanout with zero TDR, poison,
  firmware-down, scheduler-owner, preempt, or fault-report count. This isolates
  the remaining reset trigger to the capability-probe device/teardown workload,
  rather than ordinary DWM rendering or direct scanout.
- Preserved host evidence: `build/gputriage/probe695-output.txt`,
  `build/gputriage/probe695-exit.txt`,
  `build/gputriage/probe695-triton.log`, and
  `build/gputriage/live695-paging-diag.txt`.

## 0.1.696 — backing reserve survives app churn; one primary can remain blank

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem296.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; guest log epoch `58c527bf-f614-4f8d-bee4-22e6577c0199`
- KMD SHA-256:
  `1DFFBB39C35A3F9DA5B2C2CE62275B53D9BDFA689F2F25EDEC0B5C98A3E851BC`
- Triton SHA-256:
  `A2051C82D3A51A8B504C108B771785552713ADCA52D4FA05848465A024A0BF11`
- Honeykrisp SHA-256:
  `5D99DCAE62481FA7F61DCE5CE787FA32BD0520C4BF333283C96F84AC7C7ED442`
- Proven correction: two Terminal open/close cycles and one Notepad cycle
  produced no allocation-create failure, TDR, poison, KICK failure, or DWM
  restart. Cached allocations larger than one MDL use per-native-page cached
  elastic backing, while the noncached scanout reserve stayed available.
  During Terminal cycle 2, close retired 101 of 107 allocations and 3476 of
  4108 elastic pages immediately; the subsequent Notepad close retired another
  250 allocations and reduced elastic use further. Repeated read-only probes
  did not change either count.
- Direct-display result: the same DWM process continued submitting and flipping
  throughout Terminal churn, and full scanout stayed nonzero. During the
  Notepad-open transition, however, flips `0x8d` and `0x8e` selected primary
  allocation `0xffffe58dbef2a700` at scanout PA `0x103aa41c000`, which sampled
  zero on all 1450 pages. After Notepad closed, render diagnostics named each
  of the three primary PAs and flip `0x92` restored the nonzero buffer at
  `0x103abacc000`. There was no failed allocation, submit, completion, or flip
  around the blank interval.
- Conclusion: the fixed-pool/MDL starvation that crashed DWM in 0.1.695 is
  closed. The remaining black frame is an independent primary-content bug:
  either resource rotation directs rendering to the wrong swapchain identity,
  or one primary's GPU writes are not published into its scanout backing. The
  next iteration must correlate each fullscreen render target with the exact
  allocation and completion-time backing content; it must not re-enable CDD or
  reverse the documented DXGI rotation direction on inference alone.
- Preserved host evidence: `build/gputriage/live696-baseline.txt`,
  `build/gputriage/live696-terminal-open.txt`,
  `build/gputriage/live696-terminal-closed.txt`,
  `build/gputriage/live696-cycle2-open.txt`,
  `build/gputriage/live696-cycle2-closed.txt`,
  `build/gputriage/live696-notepad-open.txt`, and
  `build/gputriage/live696-notepad-closed.txt`.

## 0.1.697 — rotated render targets match physical flips; retired chains remain leased

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: boot-time bind; devnode `CM_PROB_NONE`; diagnostics level 2.
- Proven correction: separating the OM render-target snapshot from its
  non-overlapping pixel-UAV suffix rebound DWM's host RTV to the same resource
  identity that DXGI rotated and the KMD scanned out. Fullscreen completion
  records were `state=1` and all 1450 scanout pages were nonzero. The prior
  alternating all-zero primary was not reproduced.
- Stability result: Notepad and Windows Terminal opened and closed
  interactively with no TDR, poison, KICK failure, allocation-create failure,
  or DWM restart. Production device stop completed in about one second and DWM
  remained responsive on software rendering.
- Remaining failure: one app churn cycle increased pool leases from 14901 to
  19271 pages while noncached free pages fell by 4362. The display cache had
  mapped seven surfaces but retired none, and four allocation destroys remained
  pending. The obsolete three-buffer fullscreen chain therefore stayed pinned
  after the replacement chain was active.
- Preserved host evidence: `build/gputriage/live697-baseline.txt` and the
  corresponding fresh app-open/app-close pool snapshots.

## 0.1.698 — scanout retirement works; cached-elastic list races and bugchecks

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem296.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; guest log epoch `b007a269-1660-42bb-9c97-2c1ea512bd68`.
- KMD SHA-256:
  `29DAFD71D0840B8500C4E38762E041C6971FD4A70D70D64A3236B98A82F0CDBA`
- Triton SHA-256:
  `B9F18879E48F0A5C8AA8619F91843A5AF480299732A62DF81D1FBD3110B471D0`
- Proven correction: the new retirement path executed on hardware before app
  churn (`retirements=1`, `reaped=1`, pending destroys zero). Direct display
  remained active with 70 flips, fullscreen completion `state=1`, and all 1450
  scanout pages nonzero. There was no TDR, poison, KICK failure, or allocation
  failure in the baseline.
- Failure: starting Notepad and Terminal triggered bugcheck `0x139`, parameter
  1=`3` (`FAST_FAIL_CORRUPT_LIST_ENTRY`). EL2 placed the failing BRK at the
  `InsertTailList` in `AgxwBackingPoolElasticAllocateLocked`; a concurrent CPU
  in `AgxwOpenAllocationImpl` was incidental. Static reconstruction found the
  exact race introduced in 0.1.696: cached fallback provisioning called the
  `Locked` elastic allocator without `DeviceLock`, while queue allocation and
  deferred display retirement inserted/removed the same list under that lock.
- Preserved evidence: `build/gputriage/live698-baseline.txt`,
  `build/gputriage/live698-bugcheck-hv-state.txt`,
  `build/gputriage/live698-bugcheck-snapshot.txt`, and
  `build/gputriage/live698-bugcheck-hint.txt`.

## 0.1.699 — elastic-list race closed; stale 640 MiB UMD heap kills DWM

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: boot-time bind; devnode `CM_PROB_NONE`; diagnostics level 2;
  guest log epoch `fbed59ea-9202-47ab-b45f-c6732948c884`.
- KMD SHA-256:
  `42B26616B765362459A0137299BC28CDC4D94A6A36148EA0F96B7555D60918C6`
- Triton SHA-256:
  `EBB7EBB6A6B37ED15E11040F23CCB34E9CE064B66F9999C79428A05442362C35`
- Honeykrisp SHA-256:
  `A1FDA8CDB549C6CC09656374F0F0D67B083E60A926187B60333F54606D02AEF8`
- Proven correction: Notepad and Terminal churn no longer corrupted the shared
  elastic-backing list. The scanout reaper retired two more obsolete surfaces
  (`retirements 1 -> 3`, `reaped 1 -> 3`), while leased pages fell
  `13199 -> 6240`, elastic pages fell `33000 -> 14048`, and noncached free
  pages rose `50604 -> 54109`. There was no bugcheck, KMD allocation-create
  failure, or KICK failure.
- Failure: the original DWM process died before the app tasks started with
  `udwm.dll` status `0xC00001AD` (`STATUS_FATAL_MEMORY_EXHAUSTION`). Windows
  still had ample physical/commit headroom and KMD recorded no allocation
  refusal. The initiating refusal was Honeykrisp's obsolete 640 MiB
  per-process heap policy, inherited from the former fixed-AGBP allocator;
  cached KMD backing is now elastic system memory. A later stage-21 TDR on the
  replacement DWM was downstream and does not change that first failure.
- Preserved evidence: `build/gputriage/live699-baseline.txt`,
  `build/gputriage/live699-apps-open.txt`,
  `build/gputriage/live699-dwm-wer.txt`, and fresh logs under
  `build/gputriage/logs-20260821-114151-live699-apps-open/`.

## 0.1.700 — dynamic UMA budget survives repeated app and Edge churn

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem297.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 2; guest log epoch
  `4ab4b058-ec8c-417f-a845-1bf211ec65c0`.
- KMD SHA-256:
  `9DB605140165F088AEC5A081094D60BBF6A2F7639E391338A31848C69C6FB345`
- Triton SHA-256:
  `5F83F3FFED1ABFCE9AFD141FA48BD4B4F1B4D2E9A60D5A49ED83FE4433A3766E`
- Honeykrisp SHA-256:
  `E0BCC86817F8E36AB82911B3BA92DA0467F6115B11E946FC30DE075B4F2132A6`
- Proven correction: removing Honeykrisp's obsolete 640 MiB Windows heap and
  fixed-pool budget clamp allowed the standard Mesa UMA heap policy and live
  system-memory budget to govern cached allocations. The original DWM process
  stayed alive and responsive through three Terminal/Notepad open-close cycles
  and a complete Edge process-tree close/reopen cycle. No cycle produced a
  Honeykrisp bridge-failure log, KMD create-allocation failure, TDR, poison,
  outstanding fence, KICK failure, DWM restart, or current-boot application
  fault.
- Lifetime result: after cycle 2 closed, allocations fell `1321 -> 1049`,
  leased pages fell `15569 -> 14409`, elastic pages fell `70452 -> 51368`, and
  pending destroys returned to zero. After cycle 3 closed, allocations fell
  `1310 -> 1067`, leased pages fell `15569 -> 13833`, and pending destroys were
  again zero. Closing the full Edge process tree returned allocations to 1091
  and leased pages to 14181 before a clean relaunch. The scanout retirement
  reaper advanced from one to four retired/reaped surfaces and did not leave a
  deferred destroy pending.
- Direct-display result: the same DWM process reached 291 accepted direct
  flips and 347/347 completed DCP presents. The latest eight fullscreen
  completion records were all `state=1` with all `1450/1450` pages nonzero.
  Edge's ordinary GPU process loaded the installed AuroraD3D11Triton,
  DXVK D3D11/DXGI, Honeykrisp, and Vulkan modules without a backend-forcing
  launch option. AppleDisplay recorded one successful VidPN commit, source
  visible, 109 publications with zero failures, and successful brightness
  get/set/apply operations.
- Teardown result: stopping 0.1.699 through the production devnode path took
  1.689 seconds, left DWM responsive, and permitted 0.1.700 deployment before
  the single required cold boot. Same-boot re-enable remained correctly
  reboot-required.
- Preserved evidence: `build/gputriage/live700-baseline.txt`,
  `build/gputriage/live700-cycle2-open.txt`,
  `build/gputriage/live700-cycle2-closed.txt`,
  `build/gputriage/live700-cycle3-open.txt`,
  `build/gputriage/live700-cycle3-closed.txt`,
  `build/gputriage/live700-edge-open.txt`,
  `build/gputriage/live700-edge-closed.txt`,
  `build/gputriage/live700-edge-reopened.txt`, and fresh logs under
  `build/gputriage/logs-20260821-121754-live700-cycle3-edge/`.

## 0.1.701 — lightweight paging pool accepted; startup false-timeout poisons GPU

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem295.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 2; guest log epoch
  `38fffef4-db7e-4014-b7a5-300f494571f9`.
- KMD SHA-256:
  `06B3AE593EC4E447C8699BE6773D6C2BDF863D7990B12F2D772B4F44712415B2`
- Triton SHA-256:
  `9D5F040E893DA8B1132414ED3A90D0A61AE5F368C1E73724F31B13D049DE7BB0`
- Honeykrisp SHA-256:
  `076F44B5BE5B920522701C7D12E26B07C3B6710136856AC12954E708671F5A7A`
- Proven correction: the exact allocationless 64-KiB paging DMA update that
  bugchecked 0.1.700 was accepted on hardware. `PagingFailureCount` remained
  zero and there was no `VIDEO_MEMORY_MANAGEMENT_INTERNAL` 0x10E. This closes
  the public BuildPagingBuffer-status failure without weakening the exact
  read-only, segment-zero, process-owned classifier.
- Failure: during LogonUI/Explorer startup, Windows invoked TDR once. Retained
  restart failed at stage 21 with `STATUS_DEVICE_HARDWARE_ERROR`, poisoning
  the adapter and completion path before any stress program ran. DWM then
  failed in `udwm.dll`; eleven seconds later Explorer faulted in DXVK's
  `DxvkBuffer` constructor after the allocator returned no usable resource.
  That Explorer access violation was downstream of device loss.
- Crucial attribution: the TDR-entry census contained zero GPU, legacy, and
  preempt scheduler owners. All 23 accepted GPU submissions had terminalled,
  the unified completed fence was 25, KICK recorded no timeout/failure, and
  the rendered barrier mask was zero. The rolling generation-22 render record
  was therefore not a live blocked barrier or retained scheduler submission.
  This is the empty-ledger false-timeout/reset signature, not evidence that
  0.1.701's paging twin executed as AGX commands.
- Preserved evidence:
  `build/gputriage/logs-20260821-130120-live701-boot-poison/`; the exact
  diagnostic verdict is recorded above.
- Same-binary cold-boot control: the next 0.1.701 boot was healthy through
  399 accepted submissions / 398 completions, 102 fullscreen renders, and 55
  direct flips. Every sampled completed fullscreen surface was nonzero on all
  1450 display pages; paging failures, TDR, poison, KICK failures, allocation
  failures, and pending destroys remained zero. This proves the earlier
  empty-ledger TDR was nondeterministic rather than a deterministic 0.1.701
  render regression.
- Triangle gate failure: starting the exact D3D11 triangle control caused a
  held `VIDEO_MEMORY_MANAGEMENT_INTERNAL` bugcheck. EL2 read the live record as
  code `0x10E`, subtype `0xB`, embedded status
  `0xC01E0102 STATUS_GRAPHICS_ALLOCATION_BUSY`. This target dxgmms2 path treats
  that status as an invalid `BuildPagingBuffer` result. Therefore 0.1.701 did
  not close the callback contract generally: another paging request missed the
  narrow adapter-global/read-only twin classifier. The registry writer had not
  flushed its failure record, so the rejected PTE access bit was not durable;
  0.1.702 removes that unsafe restriction by isolating backing per process
  while preserving every other measured shape predicate.
- Crash evidence:
  `build/gputriage/hv-20260821-132102-live701-triangle-10e.txt`, SHA-256
  `33B4217FD9AA970E48C7E6FAF5321027EAFA0670BAE08CBE7BAD9DD3F4623D1A`.

## 0.1.702 — process-isolated paging twin; pre-context ordering exposed

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem298.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 2.
- KMD SHA-256:
  `FB2DDBB1A14F4B684B3F4DFE1F54E98E21AF20F08BA9ABB99ACE57F3B442797C`
- Initial desktop result: healthy. The checkpoint reached 217 completed GPU
  submissions, 17 direct flips, 36 fullscreen renders, and 19/19 exact DCP
  presents/completions. Every retained fullscreen completion and all 1450
  scanout pages were nonzero. Paging failures, TDR, poison, KICK failures,
  create-allocation failures, and pending destroys remained zero.
- Triangle result: failed in about four seconds with the same held bugcheck:
  `VIDEO_MEMORY_MANAGEMENT_INTERNAL` `0x10E`, subtype `0xB`, embedded
  `STATUS_GRAPHICS_ALLOCATION_BUSY`. The synchronously flushed first-failure
  record finally made the internal request authoritative: operation 11,
  detail 17 / `STATUS_INVALID_HANDLE`, flags `0x2`, level 0, start `0x1ff0`,
  16 entries, `hAllocation=NULL`, CPU-virtual mode, first VA
  `0x77ffff0000`.
- Root cause: all measured geometry matches the private per-process twin. The
  false predicate is `PagingDmaContextReferences != 0`: VidMm publishes this
  new process's scheduler pool after `CreateProcess` but before
  `CreateContext`. The process and its isolated backing already exist and are
  protected by the process/device lifetime; context callback order is not an
  ownership invariant.
- Preserved evidence:
  `build/gputriage/hv-20260821-134245-live702-triangle.txt`, SHA-256
  `DB061CAEE881670EA768F078AED318EDFA8E72641B0C6C751B9B52BF6F5E7C58`.

## 0.1.703 — pre-context paging accepted; triangle exposes retained render TDR

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem295.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 2.
- KMD SHA-256:
  `6DEB4BF8350478408141BE40B3EC1C31350C7019FD24AE43D21AFCC8B9FF46F0`
- First boot: failed before the triangle ran with the recurring nondeterministic
  empty-ledger TDR signature. There were no paging failures or outstanding
  scheduler owners at TDR entry, but retained restart failed and poisoned the
  adapter. Fresh logs are preserved in
  `build/gputriage/logs-20260821-135203-live703-boot-poison/`.
- Same-binary control boot: healthy before the test. Paging failures, TDR,
  poison, completion poison, outstanding fences, KICK failures, and
  create-allocation failures were all zero. DWM and Explorer were responsive;
  12 direct flip entries reached 63 exact DCP completions, and the retained
  scanout was nonzero on all 1450 pages.
- Paging result: fixed. The exact scheduled D3D11 triangle ran for more than a
  minute without the former `VIDEO_MEMORY_MANAGEMENT_INTERNAL` `0x10E/B`
  bugcheck. The durable paging failure count remained zero, proving that the
  process-private twin is valid before `CreateContext` and that removing only
  the context-reference admission predicate closes the 0.1.702 request.
- Next failure: the triangle exposed a real retained render stall rather than
  another paging callback rejection. Scheduler fence 274 on queue 6 remained
  outstanding for the triangle's 800x600 render. Preemption did not
  acknowledge; TDR reached stage 19 with `STATUS_DEVICE_HARDWARE_ERROR` and
  poisoned both the adapter and completion path. DWM restarted, source
  visibility was withdrawn, and the last retained scanout sampled zero on all
  1450 pages. The triangle process itself remained responsive, so process
  liveness is not a GPU-success criterion.
- Preserved failure logs:
  `build/gputriage/logs-20260821-135623-live703-triangle-tdr-stage19/`.
  At capture, `PAGING_DIAG failure=0`, `TDR_FENCE_CENSUS outstanding=1`
  (`oldest_fence=274`, `oldest_queue=6`), `TDR_RECOVERY attempts=1 stage=19`,
  `poison=1`, and `completion_poison=1`.

## 0.1.704 — queue UAT reconciliation closes the triangle render stall

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem299.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 2; guest log epoch
  `130f9ff9-b052-4619-9ecd-fcaa76efa150`.
- KMD SHA-256:
  `A68EEDF0991AF678BB1B1BFDD7806E8B4ED9D727DC5E1333EFDA3F876D770A77`
- Triton SHA-256:
  `9D3520BA50F1320CBEC095877697984D551DE6C2F260E53CBCD1F2BCD4707D59`
- Honeykrisp SHA-256:
  `2996CCFEF84F5909A4A54F0BADAFE431831930B88C77C81C915711A9B518F395`
- Proven correction: the exact `AuroraD3D11Triangle700` scheduled task ran
  for more than 110 seconds and returned `0x00000000`. The scheduler advanced
  from fence 320 to 1426 with no paging failure, TDR, poison, completion
  poison, KICK failure, submit failure, or outstanding fence. This closes the
  0.1.703 retained render stall rather than merely avoiding its timeout.
- UAT result: every sampled generation resolved the formerly orphaned queue
  allocations before firmware publication. The `tilemap`, `heapmeta`, and
  `preempt` DVAs all had `walk=0` with nonzero physical addresses at the
  baseline, 8-second, 60-second, 110-second, and final checkpoints, including
  after their virtual and physical addresses changed. This is the direct
  hardware proof for same-root VidMm parent mutation reconciliation.
- Display result: direct scanout remained active throughout. Exact DCP
  presents/completions advanced from 31/31 to 114/113 with one normal in-flight
  present at capture; maps advanced 4 to 8 and exact retirements 1 to 5. All
  1450 scanout pages and every retained fullscreen completion were nonzero.
- Lifetime result: after the triangle exited, context teardown was 28/28/0,
  device teardown 18/18/0, process teardown 4/4/0, deferred destroys were
  fully reaped, and pending destroys were zero. Leased pages fell from 14679
  at baseline to 13617 after the task despite a 15213-page high-water mark.
- Application result: three ordinary Notepad, Windows Terminal, and Edge
  open-close cycles all kept the original DWM PID responsive. Each application
  loaded Triton, DXVK D3D11/DXGI, Honeykrisp, and the Vulkan ICD automatically
  from the installed DriverStore; Edge was launched with only `about:blank`
  and no GPU/backend flag. Direct flip entries accepted by the physical path
  advanced from 107 to 251 and exact DCP completions advanced from 113 to 261.
- App lifetime result: the first fully open state reached 1165 allocations and
  15855 leased pages. After closing cycle 1, cycle 2, and cycle 3, allocation
  counts were 757, 801, and 796; the final leased count was 13673 versus 13617
  before app churn. Live device/context counts returned exactly to 20/34,
  teardown reached context 93/93/0, device 60/60/0, process 13/13/0, and
  pending destroys remained zero.
- No current-boot System or Application error event matched display, DWM,
  Direct3D, TDR, bugcheck, or AppleAgxWddm failure. This result closes the
  triangle/UAT regression and the bounded ordinary-app churn gate. Physical
  panel smoothness over a long interactive session and diagnostics-off
  performance remain open before declaring the 60 Hz desktop complete.
- Preserved evidence:
  `build/gputriage/logs-20260821-142823-live704-triangle-pass/`.

## 0.1.705 — diagnostics-off isolates the remaining UMA handoff cost

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem300.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 0.
- KMD SHA-256:
  `6F61B57D4871C7AC8D38D689C44552977056C047697D6B4040AC0CF067E13E33`
- Triton SHA-256:
  `7171C5C5D100040162D34022C1F99B21A3A040D46D39F9C3B49A42EE71BD214E`
- Honeykrisp SHA-256:
  `541FB4511D1824DAE358BB50D730D23C7FEBCC44BE0B5087BB8236FA8CE5E8A0`
- Controlled performance result: the exact 600-frame, 800x600
  `AuroraD3D11Triangle700` run completed in 49.148 seconds, or 12.208 fps.
  The identical 0.1.704 diagnostics-level-2 run took 111.2 seconds, or 5.40
  fps. Removing diagnostic work therefore improved this test by 2.26x, but
  it remains far below the 60 fps acceptance target.
- Correctness result: the scheduler reached fence 1586 with zero paging
  failures, TDRs, poison, completion poison, KICK failures, or outstanding
  submissions. Direct scanout stayed active and all 1450 sampled pages were
  nonzero. Deferred-destroy count returned to zero.
- Remaining bottleneck evidence: `AllocationShadowCopyOutBytes` advanced from
  1,758,003,200 to 5,178,982,400 during the triangle, about 3.42 GiB of
  fallback copy-out traffic. The conservative per-submit read declaration
  also still makes KMD walk and hand off every declared page. Diagnostics were
  therefore a large multiplier, not the remaining root cost; the next build
  must measure the read-set flush, retain, and writeback stages separately.
- Deployment-path result: disabling NTAS0024 completed in 1173 ms without a
  fault, and the stopped device accepted the new package directly. A same-boot
  restart failed closed with the expected reboot-required PnP state; one cold
  boot loaded 0.1.705 cleanly. Windows did not expose a separate BasicDisplay
  devnode and live WARP screen updates were not proven, so software-display
  takeover remains open even though the shortened deploy workflow works.
- Preserved evidence:
  `build/gputriage/live705-baseline-paging.txt` and
  `build/gputriage/live705-triangle-final-paging.txt`.

## 0.1.706 — stage timing identifies redundant shadow publication

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem301.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v103/9944.
- KMD SHA-256:
  `8DC130119618835AC305667AE3072608B064E7E9AD6B52D96E22BDD880217DF9`
- Triton SHA-256:
  `3D66E47B1D4EB7C28A9309E55ED9B3A294E28CB731030747673ABA547453479E`
- Honeykrisp SHA-256:
  `4D83778658E81E242EF38A08780A25E670FF6DFA16065736CF225CA4150E2287`
- Controlled result: the same 600-frame, 800x600
  `AuroraD3D11Triangle700` task completed successfully in 65.655 seconds
  (9.14 fps). The counters-only timing tax makes this result unsuitable as a
  release-performance comparison with diagnostics-off 0.1.705; its purpose is
  to partition the remaining submit cost.
- Read-set result: 2,025 additional submit callbacks processed 386,530 read
  ranges covering 560,117,268,480 bytes and walked 34,186,845 native 16-KiB
  pages. Read synchronization consumed 449,854,149 QPC ticks (18.744 s at
  24 MHz). Read-reference retention consumed 59,522,607 ticks (2.480 s).
- Write result: exact attachment retention consumed only 2,965,150 ticks
  (0.124 s), but completion finalized 723,550 shadow references and consumed
  746,807,745 ticks (31.117 s). `AllocationShadowCopyOutBytes` advanced by
  11,851,776,512 bytes. This proves that per-page alias map/flush/copy/unmap
  writeback is the largest measured stage, followed by the whole-device read
  handoff; neither DCP flip nor submission bookkeeping is the bottleneck.
- Correctness/lifetime result: paging failures, TDR, poison, completion poison,
  KICK failures, create-allocation failures, and outstanding fences remained
  zero. The scheduler reached fence 2373, direct scanout reached 529 exact DCP
  completions, pending destroys returned to zero, all four deferred destroys
  were reaped, and context/device/process teardown reported no failures.
- Deployment result: live device stop completed in 1363 ms without a fault;
  the stopped node accepted 0.1.706, refused its expected same-boot second
  start, shut down normally in about six seconds, and cold-bound the sole new
  package.
- Preserved evidence:
  `build/gputriage/live706-baseline-paging.txt` and
  `build/gputriage/live706-triangle-final-paging.txt`.

## 0.1.707 — one-pass hash traversal defeats completion batching

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem302.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v103/9944.
- KMD SHA-256:
  `8876FC190D9DCD420D60F7A664CEE3FEEA80A11E89DD7F813F21DBBFD3117A25`
- Controlled result: the exact 600-frame task returned success in 64.476
  seconds (9.31 fps), with zero paging failure, TDR, poison, completion poison,
  KICK failure, or outstanding fence. Direct scanout completed 93 exact DCP
  presents, all 27 deferred destroys were reaped, pending destroy returned to
  zero, and context/device/process teardown had no failures.
- Performance verdict: completion timing did not improve. The controlled delta
  finalized 44,950 references in 45,465,849 QPC ticks, or 1,011 ticks / 42.1
  microseconds per page at 24 MHz, matching the 0.1.706 per-page cost. The
  0.1.707 loop walks the token table in hash-slot order: when it first visits a
  middle page it observes an unfinalized predecessor but then immediately
  falls through and finalizes that middle page. By the time the true run start
  is visited, the candidate is already fragmented. The byte/cache contract is
  correct, but the single-pass traversal makes the intended batch effectively
  unreachable.
- Required correction: use two completion passes. The first pass handles only
  true run starts and finalizes every successful batch; the second publishes
  any residual or stale pages through the existing per-page path. This removes
  hash-order dependence without weakening failure fallback.
- Preserved evidence:
  `build/gputriage/live707-baseline-paging.txt` and
  `build/gputriage/live707-triangle-final-paging.txt`.

## 0.1.708 — physical-key traversal still does not form writeback runs

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem303.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v103/9944.
- KMD SHA-256:
  `6F3D3AF651C8F6BA1DDCEE29D4D9DC33B2BE08F4419A510ED722902201E9B1C3`
- First-boot rejection: desktop startup finalized 220,400 references in
  293,899,932 QPC ticks (12.25 seconds), Windows invoked TDR, and retained
  firmware restart failed at stage 21 with `STATUS_DEVICE_HARDWARE_ERROR`.
  The adapter was poisoned before the controlled task, so its immediate
  `D3D11CreateDeviceAndSwapChain` failure is not a benchmark result.
- Clean-retry result: the identical binary completed the exact 600-frame task
  in 52.295 seconds (11.47 fps), with zero paging failure, TDR, poison,
  completion poison, KICK failure, outstanding fence, or teardown failure.
  Direct scanout completed 141 exact DCP presents and all six eligible cached
  display surfaces retired.
- Performance verdict: the intended batch still did not engage. The controlled
  delta finalized 166,750 references in 170,961,820 QPC ticks, or 1,025 ticks /
  42.7 microseconds per page at 24 MHz, statistically the same per-page cost as
  0.1.706 and 0.1.707. The physical-address hash is a correct deduplication key,
  but physical adjacency is not a reliable proxy for consecutive allocation
  page order on this workload. The faster wall time is therefore not evidence
  for the proposed mechanism.
- Required correction: preserve an ordered writeback sidecar when references
  are retained, keep the physical hash for deduplication, and form batches from
  consecutive allocation/page-index entries. Batch success/fallback counters
  must prove the fast path on hardware; the per-page publisher remains the
  exact failure fallback.
- Preserved evidence:
  `build/gputriage/live708-baseline-paging.txt` (poisoned first boot),
  `build/gputriage/live708-retry-baseline-paging.txt`, and
  `build/gputriage/live708-triangle-final-paging.txt`.

## 0.1.709 — ordered batches work; cache publication remains per-byte cost

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem302.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v104/9976.
- KMD SHA-256:
  `FFF8641B233964C25DE56CD3225BC1BF55620957E296AADFE5BABC30F71CAA43`
- Controlled result: the exact 600-frame task returned success in 50.931
  seconds (11.78 fps), with zero paging failure, TDR, poison, completion poison,
  KICK failure, outstanding fence, allocation failure, or teardown failure.
  Direct scanout completed 217 exact DCP presents and seven eligible cached
  display surfaces retired.
- Mechanism proof: the controlled delta attempted 2,093 ordered batches and
  all 2,093 succeeded, covering all 131,950 writeback references with zero
  fallback. The mean batch was 63.0 native pages, so fragmented backing PFNs no
  longer prevent the intended one-megabyte publication path.
- Performance verdict: reducing reserved-map calls was not the dominant win.
  Completion still consumed 135,068,508 QPC ticks for 131,950 references, or
  1,024 ticks / 42.65 microseconds per page at 24 MHz, unchanged from the
  0.1.706 through 0.1.708 per-page cost. The path still invalidates every
  cached backing page, copies every written byte into VidMm's source pages, and
  cleans every destination page before exposing the fence; those byte/cache
  operations now dominate rather than mapping call count.
- Required correction: remove the shadow-to-VidMm publication for ordinary
  GPU render targets by making one unified-memory allocation authoritative for
  both GPU and CPU/display consumers. Until that contract is proven end to end,
  retain this exact batch path as the safe fallback. Do not weaken cache
  maintenance or publish a fence before authoritative bytes are visible.
- Preserved evidence:
  `build/gputriage/live709-baseline-paging.txt` and
  `build/gputriage/live709-triangle-final-paging.txt`.

## 0.1.710 — canonical direct scanout works; presentation is now limiting

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem303.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v105/9992.
- KMD SHA-256:
  `E4F75A1AEE7887124CD25355D6DE011FCC4AFB0B0C212613449BA67C3DA8B110`
- Controlled result: the same interactive-session 600-frame task returned
  success in 47.421 seconds (12.65 fps), versus 50.931 seconds (11.78 fps) on
  0.1.709. There were zero paging failures, TDRs, poison events, KICK failures,
  outstanding fences, allocation failures, or CDD presents.
- Mechanism proof: the controlled delta terminalized 76,954 write references
  in only 118,147 QPC ticks (4.92 ms total). Of those, 76,850 direct-primary
  references used canonical backing and only 104 ordinary CPU-visible
  references copied. The previous 23.7 MiB-per-frame direct-primary publish is
  gone. Direct DCP scanout remained active and exact; the boot advanced through
  more than 900 successful fullscreen flips without a reject or uncertain
  completion.
- Stability/lifetime result: Windows Terminal and Notepad opened together while
  Edge remained on its normally registered Aurora D3D11/DXVK/Honeykrisp stack.
  DWM, Explorer, Terminal, Notepad, and Edge remained responsive. Closing the
  two test apps reduced active allocations from 1,444 to 1,117, UAT states
  from 36 to 26, shadow records from 217 to 185, leases from 651 to 519, and
  leased pages from 16,603 to 14,535. Pending destroy stayed zero; all queue
  destroys succeeded and no firmware fault appeared.
- Performance verdict: canonical display completion is proven but is not the
  remaining frame-rate limit. Across the controlled run, all 900 KMD submits
  consumed 157,544,501 QPC ticks (6.56 seconds) and read synchronization used
  56,442,652 ticks (2.35 seconds), leaving about 40.9 seconds outside KMD
  submission. The 600 redirected app presents produced only 16 new physical
  compositor flips. The next iteration must attribute and remove the
  redirected-present/compositor serialization without weakening allocation
  ordering; reverting canonical backing or re-entering CDD is not justified.
- Preserved evidence:
  `build/gputriage/live710-triangle-baseline-paging.txt`,
  `build/gputriage/live710-triangle-interactive-run.txt`,
  `build/gputriage/live710-triangle-final-paging.txt`,
  `build/gputriage/live710-apps-open-paging.txt`, and
  `build/gputriage/live710-apps-killed-paging.txt`.

## 0.1.711 — vsync retirement was already being sent; hypothesis refuted

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem307.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v106/10040.
- KMD SHA-256:
  `2728BC14C458137A5FDE762AB70D03FCFCC7F874EE147D127A284F1194B158F5`
- Hypothesis under test: the sub-1 fps desktop was dxgkrnl never receiving a
  datum that retires a completed flip. `AgxwDisplayVsyncWorker` chose its
  payload by a fixed ladder (MPO2 > MPO > legacy), so once type 10 had ever
  been enabled it published `CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2` with
  `MultiPlaneOverlayVsyncInfoCount = 0` forever. Every flip this driver makes
  arrives through the legacy `SetVidPnSourceAddress` DDI and is retired only by
  `CrtcVsync.PhysicalAddress`, so that payload would retire nothing. 0.1.710
  measured 1,100 accepted flip presents in 1,470 s, 1.336 s each, which is a
  timeout cadence rather than a damage cadence.
- Change: report the interrupt type that can retire the flip actually
  outstanding. MPO3 completions keep their PresentId payload; otherwise the
  legacy cookie is published whenever dxgkrnl subscribed to it. Added the
  `VSYNC_NOTIFY` record: the three live subscriptions, a per-type published
  count, and the address the legacy payload carried.
- REFUTED, and the new counter is what refutes it. Live on 0.1.711:
  `VSYNC_NOTIFY enabled=1/0/0 notify=3221/0/0
  reported_address=0x00000000016b0000`. dxgkrnl had enabled ONLY the legacy
  type 3; MPO and MPO2 were both off. The old ladder therefore already fell
  through to its legacy branch, so the driver was already publishing
  `CrtcVsync.PhysicalAddress`, and it was already a real VidMm cookie rather
  than the inherited POST framebuffer. The reorder is a behavioural no-op on
  this configuration. It is retained because it is still the correct selection
  rule if MPO2 is ever enabled mid-session, and because the evidence it adds is
  what makes the next iteration cheap.
- Controlled result: the exact 600-frame, 800x600 windowed D3D11 task took
  53.023 s (11.32 fps) against 51.965 s (11.55 fps) re-measured on 0.1.710.
  That is no change. Panel throughput over the same window was 2.07
  presents/s. Zero paging failures, TDRs, poison, or flip poison.
- The result that matters is a different counter in the same run.
  `FLIP_PRESENT entry +700 ready +100 reject +600 reject_reason=2`
  (`AGXW_FLIP_REJECT_NOT_FLIP`): exactly one rejection per app frame. The
  sample requests `DXGI_SWAP_EFFECT_DISCARD`, the legacy bitblt model, so its
  windowed present reaches `AgxwPresent` with `Flags.Blt` and the render-context
  path answers `STATUS_INVALID_PARAMETER`. The operator confirms the window has
  never rendered on any build: it is black, and white after a resize.
- Two consequences. First, the 0.1.705 through 0.1.710 fps series measured a
  loop whose pixels are discarded in the kernel, so those numbers describe the
  failure path. Second, this run cannot measure a compositor ceiling at all:
  the only animating window contributed no damage, so "DWM composited 2.07
  times per second" may mean there was nothing to composite. A damage source
  that actually reaches DWM is a prerequisite for any further display
  measurement.
- `STATUS_INVALID_PARAMETER` is also not the documented way to decline a
  present. `STATUS_GRAPHICS_CANNOTCOLORCONVERT` is, and the same function
  already uses it for its not-ready case.
- Submit cost is unchanged and remains the standing structural problem: 1,288
  submits consumed 389,207,522 QPC ticks at 24 MHz, 16.2 s of CPU across a
  53.0 s window, or 12.6 ms per submit.
- Preserved evidence: `build/gputriage/bench-tri600-{before,after,delta}.txt`.

## 0.1.712 — batching works and is not the win; the byte cost and a sleep are

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem308.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v107/10104.
- KMD SHA-256 recorded in `build/gputriage/` alongside the capture.
- Change: stage direct (non-shadow) pages into one pre-allocated MDL and clean
  them in runs of up to 512 instead of one `MmMapLockedPagesSpecifyCache` /
  `KeFlushIoBuffers` / `MmUnmapLockedPages` cycle per 16 KiB page. An MDL names
  pages by PFN rather than by physical range, so a run shares one mapping
  without being physically contiguous. The set of pages cleaned and the
  direction of the clean are unchanged. Also wrapped all three blocking waits
  in the submit DDI so their elapsed time is counted apart from real work.
- Mechanism proof: `SUBMIT_PERF_READ_FLUSH runs=6161 pages=3082899
  fallback=0`. That is a mean of 500 native pages per run against a 512-page
  window with no page falling back to the single-page publisher, so the batch
  engaged exactly as intended and mapping calls fell by about 500x.
- Performance verdict: the batch is not the win. Read-set sync fell only from
  about 9.0 ms per submit to 7.98 ms, and `flush ticks` is 38,699,675 of the
  stage's 45,954,121 -- 84% of the read-set sync is still inside
  `KeFlushIoBuffers` itself. Per page the clean costs 12.55 QPC ticks (523 ns),
  and 3,082,899 pages have been cleaned since boot: about 50 GiB of cache
  maintenance to service 240 submits. `KeFlushIoBuffers` cost is proportional
  to bytes, so removing mappings could never have removed it. The next
  reduction has to come from flushing FEWER pages, not from flushing them more
  efficiently.
- Sleep verdict, and this is new: `SUBMIT_PERF_WAIT barrier=33460243/171`.
  The prior-events retirement wait slept 171 times for 1,394 ms total, or
  **8.15 ms per sleep** against the 1 ms it asked for, because
  `KeDelayExecutionThread` rounds up to system timer granularity. Averaged over
  240 submits that is 5.81 ms per submit of pure waiting. `SUBMIT_PERF` ticks
  is QPC wall-clock, so this was previously indistinguishable from computation
  and was being counted as driver CPU cost. Transport waits were 0/0.
- Partition after this build, per submit across 240 submits: 23.83 ms total =
  7.98 read-set sync (6.72 of it the flush) + 5.81 barrier sleep + 1.12 read
  retain + 0.08 write + 8.84 ms still unattributed. Absolute totals are
  inflated by first-boot work; the ratios are the result.
- Correctness: zero paging failures, TDRs, poison, completion poison, KICK
  failures, or flip poison. Direct scanout active, `presents=83/82
  completions=82 abandoned=0`. `VSYNC_NOTIFY enabled=1/0/0 notify=994/0/0`
  unchanged from 0.1.711.
- Two targets follow, both now measured rather than inferred. Remove the
  barrier sleep when the lock-free drain already retired the prior events, and
  reduce the flushed page set -- which requires settling whether AGX
  AttrIndex 2 snoops CPU caches at all. The tree currently contradicts itself:
  `AppleAgxWddmCaps.c` asserts non-coherent, `ZEROCOPY-DESIGN.md` asserts
  IO-coherent, and Linux runs the same silicon with `bo_sync_for_device` as a
  no-op. That must be settled by a gated hardware experiment, never assumed.

## 0.1.713 — a never-written primary must not reach the panel

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem307.inf`; boot-time bind; devnode
  `CM_PROB_NONE`; diagnostics level 1; paging diagnostics ABI v108/10120.
- Defect, captured live on 0.1.712 while the panel was stuck black after the
  operator opened the Start menu: `SCANOUT_FULL byte_or=0x00
  nonzero_pages=0/1450`. Every page of the buffer DCP was scanning out was
  zero, while the flip that published it completed normally
  (`completions=163 completed=163 abandoned=0`, generation == dequeued ==
  completed). This was never a dropped flip, a poison, or a TDR. The driver
  published a black buffer and the panel faithfully showed it.
- Mechanism: `AgxwBackingPoolLeaseLocked` zeroes every new lease, so a primary
  created for a new swapchain is black until its first render retires. The only
  content gate on the flip path,
  `AgxwDisplayAllocationGpuWritePendingLocked`, asks whether a GPU write is in
  FLIGHT -- which is false for a buffer nobody has drawn into yet. A brand-new
  primary was therefore publishable the instant `SetVidPnSourceAddress` named
  it. 0.1.696 measured the same thing during a Notepad open and it was worked
  around in the UMD; the KMD still had no rule.
- Change: track, per allocation, whether a GPU write into it has ever
  COMPLETED, recorded in `AgxwCompleteAllocationShadowReferenceLocked` where
  `Succeeded && had_gpu_write` is already established, and deliberately not
  gated on the diagnostics level because it is a functional ordering input.
  The flip worker holds a flip whose primary has never held a completed write
  while `DisplayFlipCompletedGeneration != 0`, i.e. while something correct is
  already on the panel. Publication moves strictly LATER, never earlier: no
  cache maintenance is skipped and no fence is exposed before its bytes are
  visible. Bounded at 8 worker passes so a legitimately black primary -- a lock
  screen, a blanked desktop -- can never wedge the panel.
- Result: `SCANOUT_FULL byte_or=0xff nonzero_pages=1450/1450`. The panel holds
  a fully non-zero frame. `DISPLAY_FIRST_FRAME held=8 forced=2`.
- Defect found by its own counters, fixed in 0.1.714: `held` stopping at
  exactly the bound with `forced` then climbing is the signature of a latched
  budget. `DisplayFirstFrameHoldTicks` was reset only on the not-applicable
  path, so the first forced publication left it above the bound for the rest of
  the boot and every later never-written primary was published immediately
  without holding. The gate therefore protected the first app open and nothing
  after it. Reset the budget when forcing, so each episode gets its own.
- Unchanged and still open: `VSYNC_NOTIFY reported_address=0x0` with recent
  `SCANOUT_EVENT` entries carrying `primary=0x0`. The flip retirement cookie we
  publish is zero. Whether dxgkrnl can retire against a zero cookie, and where
  `DisplayPendingPresent.PrimaryAddress` becomes zero, is the next display
  question.
- Submit cost unchanged as expected: `SUBMIT_PERF_READ_FLUSH runs=12314
  pages=6155028 fallback=0`, `SUBMIT_PERF_WAIT barrier=46117588/258`.

## 0.1.714 — the hold budget resets per episode; coherency knob added

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz
- Package state: sole package `oem307.inf`; diagnostics level 1; paging
  diagnostics ABI v108/10120.
- Change 1: give each never-written primary its own hold budget. 0.1.713 reset
  `DisplayFirstFrameHoldTicks` only on the not-applicable path, so the first
  forced publication left it latched above the bound and every later app open
  published a black primary immediately. The hardware signature was exact:
  `DISPLAY_FIRST_FRAME held=8 forced=2` with `held` stopping at precisely the
  bound. After the fix the same counter reads `held=16 forced=2`, so the budget
  is being restored per episode as intended, and `SCANOUT_FULL byte_or=0xff
  nonzero_pages=1450/1450`.
- Change 2: `AgxwDirectFlushPolicy`, an off-by-default driver-key DWORD that
  skips ONLY the whole-device advisory read-set clean, leaving shadow copies,
  attachment retention, writeback publication and the per-page USC and plan
  syncs untouched. It exists because the question it answers is not answerable
  from the source: `AppleAgxWddmCaps.c` asserts AttrIndex 2 is not a coherent
  cache domain, `ZEROCOPY-DESIGN.md` asserts AGX shared mappings are
  IO-coherent with CPU caches, Linux runs the same silicon with
  `bo_sync_for_device` registered as a no-op, and this driver's own firmware
  ring is CPU-cached with GPU AttrIndex 2 and nothing but a memory barrier.
  0.1.712 measured the stake: 50 GiB of cache maintenance since boot to service
  240 submits, 84% of the read-set stage.
- Deployment note worth keeping: `Enable-PnpDevice` after a deploy can fail
  silently. One boot came up with the devnode still `CM_PROB_DISABLED`, which
  presents as a very slow boot, a `Win32_VideoController` that still reports the
  new driver version, and a probe that answers `agxw_not_found`. Always read
  back the devnode problem code after enabling.
- Tooling: `tools/gputriage/set-agx-tunable.sh` reads or writes any driver-key
  DWORD knob, resolving the PLUGPLAY_REGKEY_DRIVER node from the devnode's
  `Driver` value rather than hardcoding a class index, and flushes the hive so
  the value survives the reboot it exists to be read on.

## 0.1.715 — a hold that spun; 0.1.716 — interrupt-driven retirement

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz; diagnostics level 1; ABI v108/10120.
- 0.1.715 replaced the first-frame hold's pass count with a two-second
  interrupt-time deadline, reasoning that a pass count has no fixed relation to
  how long a first render takes. The reasoning was right and the change was
  wrong: holding does not park the flip worker, it breaks the dequeue loop and
  the worker re-arms immediately, so the pass count was also the only thing
  bounding the spin.
- 0.1.715 hardware result, a regression and worth recording in full:
  `DISPLAY_FIRST_FRAME held=90121` against `held=16` on 0.1.714. That spin
  starved the completion path until `poison=1` and `completion_poison=1`, and a
  poisoned firmware gates the ISR, so the level-triggered mailbox FIFO was never
  drained and re-asserted forever: `ISR entries=1573520 claims=244` against a
  healthy 8897/8897/0. `SUBMIT_PERF calls=24`. The desktop never drew LogonUI.
  The lesson is narrow and worth keeping: before changing what bounds a loop,
  find out what else that bound was load-bearing for.
- 0.1.716 restores the pass bound and keeps the interrupt work. Clean:
  `poison=0 completion_poison=0`, `ISR entries=3080 claims=3080`,
  `DISPLAY_FIRST_FRAME held=16 forced=2`, `SCANOUT_FULL byte_or=0xff
  nonzero_pages=1450/1450`.
- Interrupt-driven retirement, measured: `SUBMIT_PERF_WAIT barrier=19023665/221`
  is 3.59 ms per wait against 8.15 ms on 0.1.712, or 2.3 ms per submit against
  5.81 ms. The wait now sleeps once until the existing 200 ms deadline and is
  woken by the completion the firmware doorbell already delivered, instead of
  re-querying every timer tick. What is left is real GPU latency rather than
  timer granularity.
- Context for why this was available at all: the doorbell interrupt was always
  working. `ISR entries=8897 claims=8897 unclaimed=0` with 18,433 mailbox
  messages on 0.1.712, while the submit path slept on a timer waiting for what
  the interrupt had already delivered. Asahi's driver on this silicon has no
  such wait: the mailbox recv-not-empty IRQ (`devm_request_irq`,
  `drivers/soc/apple/mailbox.c:371`) delivers `MSG_RX_DOORBELL` and
  `recv_message` drains the rings immediately, with no `msleep`, `udelay` or
  `usleep_range` anywhere on the completion path.
- Also in 0.1.715/0.1.716, from the driver-wide inefficiency audit:
  `AgxwQueueElideRedundantPriorBarriersLocked` is now called. It was built end
  to end -- snapshot, terminal receipts, proof core, diagnostics -- and had zero
  callers, so every submission carried a firmware barrier on the previous one
  even after it had provably retired. It fails closed: a barrier is shed only
  when the terminal receipt matches token, scheduler fence, queue id, queue
  generation, pipe and target stamp exactly. First hardware read was
  `BARRIER_ELISION attempts=0` because the run never reached a second
  submission on the same queue; it needs a real workload to exercise.
- Allocation-DDI registry traces are gated on the diagnostics level, which the
  driver's own rule already required; the page-table transaction zeroes its used
  prefix instead of 130 KB twice per paging operation; and the UAT table lookup
  on the innermost page-walk step stops at the populated count instead of
  scanning all 256 slots to prove a negative.

## 0.1.717 — unbounded hold spins; 0.1.718 — re-bounded, ledger walk hoisted

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz; diagnostics level 1; ABI v108/10120.
- 0.1.717 acted on the root cause of the app-open blank, which a dedicated
  investigation had established: the flipped primary is a freshly created,
  zero-filled direct-scanout allocation, and dxgkrnl retargets scanout onto it
  with an address-set that carries no content promise. `FLIP_PRESENT ready=235`
  against `DISPLAY_SCANOUT presents=317` shows a large share of physical flips
  have no originating present at all, and the driver's own comment says dxgkrnl
  programs the source address for a desktop that never presents. DWM is
  damage-driven, so it does not compose into that buffer until the next damage,
  which on a static desktop is seconds away. No timeout can fix it; 0.1.713
  through 0.1.715 only chose how long the panel showed black before showing it
  anyway.
- The semantics were right and the implementation was wrong, for the second
  time in three builds. Holding does not park the flip worker: it breaks the
  dequeue loop, and the scheduler DPC re-invokes the worker immediately, so
  whatever bounds the hold is also the only thing bounding the spin. Removing
  the bound entirely made the spin unbounded.
- 0.1.717 hardware result: `DISPLAY_FIRST_FRAME held=1138296 forced=0`,
  `poison=1`, `completion_poison=1`, and the gated ISR storming an undrained
  level-triggered FIFO at `ISR entries=1262189 claims=224`. The guest never
  reached LogonUI. Identical failure shape to 0.1.715's `held=90121`.
- 0.1.718 restores the pass bound for both cases and keeps the address-set
  flags plumbed through to the flip worker, so the correct semantics can land
  as soon as the hold actually parks. Parking means the worker must stop
  re-evaluating a held generation until that allocation's completed-GPU-write
  count changes; the re-arm on write completion already exists, the suppression
  in between does not.
- 0.1.718 also hoists the aperture-ledger walk in
  `AgxwAllocationSourcePagesMapped` out of its per-subpage loop. The four
  subpages of a native 16-KiB page belong to one allocation and therefore to the
  same candidate mappings, so the 4096-slot ledger scan and its inner PFN walk
  were repeated four times per page; a full-surface copy-out is O(pages x
  allocation pages) on top of that. The hoist is exactly semantics-preserving:
  same mappings examined, same PFNs compared, same order.
- 0.1.718 hardware result, clean: `poison=0`, `completion_poison=0`,
  `ISR entries=4751 claims=4751` with no unclaimed entries,
  `DISPLAY_SCANOUT presents=169/169 completions=169 abandoned=0`,
  `DISPLAY_FIRST_FRAME held=16 forced=2`, `SCANOUT_FULL byte_or=0xff
  nonzero_pages=1450/1450`. Interrupt-driven retirement improved again:
  `SUBMIT_PERF_WAIT barrier=22825443/322` is 2.95 ms per wait against 3.59 ms on
  0.1.716 and 8.15 ms before the event existed. 600 submits consumed
  277,170,438 QPC ticks, 19.2 ms each at this point in the boot.

## 0.1.719 — parking works, the write signal does not; 0.1.720 — audit batch

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz; diagnostics level 1; ABI v108/10120.
- 0.1.719 made the flip worker PARK rather than spin, so a content-free
  address-set could be held with no bound. The worker recorded the adapter-wide
  completed-GPU-write generation when it held, and the queue gate refused to
  re-queue while that generation was unchanged.
- The park itself worked: the spin fell from `held=1138296` on 0.1.717 to
  `held=6139`. The unbounded hold still wedged the boot, and the counters say
  why: `held=6139 forced=0`, `poison=1`, `completion_poison=1`,
  `SUBMIT_PERF calls=23`, `presents=48/48`, and the operator confirms nothing
  was ever presented, no LogonUI.
- The signal is the problem, not the bound. `GpuWriteCompletedCount` only counts
  writes that reach `AgxwCompleteAllocationShadowReferenceLocked` with
  `Succeeded && had_gpu_write`. The early boot surfaces are not composed through
  that path, so their count stays zero forever and an unbounded hold waits
  forever. Publication cannot be gated on that signal without a bound until the
  signal is provably complete. Recorded rather than retried: three builds have
  now failed on this gate for three different reasons, and the correct fix for
  the app-open blank is upstream of it, in what the UMD advertises as
  scanout-capable.
- 0.1.720 keeps the bounded gate and ships the driver-wide inefficiency batch.
  The adapter-global full-sync walkers are deleted: they copied the whole
  allocation list on every submit, which ZEROCOPY-DESIGN.md measures at 55,000
  to 75,000 pages per run and calls unusable, and they had no callers left once
  the per-reference token path landed. `AgxwCaptureUpdate`'s roughly forty-five
  interlocked full-barrier stores per UPDATE_PAGE_TABLE are gated on the
  diagnostics level, which the driver's own contract already required and this
  site predated. `AgxwAllocationSourcePagesMapped` walks the 4096-slot aperture
  ledger once per native page instead of once per subpage; the four subpages
  share an allocation and therefore share candidate mappings, so the walk and
  its inner PFN comparison were running four times over.
- One host gate needed updating and it is worth saying why it was safe:
  `check-submission-writeback.py` used the deleted walker purely as a slice
  delimiter to extract the finalize function's body, not as a contract
  assertion. Re-anchored to the function that now follows finalize.
- 0.1.720 hardware result, clean: `poison=0`, `completion_poison=0`,
  `ISR entries=5496 claims=5496` with none unclaimed,
  `DISPLAY_SCANOUT presents=130/130 completions=130 abandoned=0`,
  `SCANOUT_FULL byte_or=0xff nonzero_pages=1450/1450`,
  `DISPLAY_FIRST_FRAME held=80 forced=10`. Submit cost fell to 16.1 ms per
  submit across 407 submits, against 19.2 ms on 0.1.718 at the same point in a
  boot. `SUBMIT_PERF_WAIT barrier=20323646/274` is 3.09 ms per wait.

## 0.1.721 — the shadow gate never waits; submit cost 15.2 ms

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz; diagnostics level 1; ABI v109/10136.
- Change 1: the leaf-transaction scrub uses `RtlZeroMemory` instead of
  `RtlSecureZeroMemory`. It runs at the end of every SUCCESSFUL commit, not only
  on abort, so it is on the paging hot path at roughly 32 KiB per
  UPDATE_PAGE_TABLE. The secure variant lowers to a byte-at-a-time loop on this
  target, which this driver measured itself and recorded the disassembly for in
  `AgxwBackingPoolLeaseLocked`. The buffer is adapter-owned scratch that is
  reused and never freed and every field is written before it is read again, so
  the secure variant bought nothing; the page-table transaction next door
  already plain-zeroes the identical shape.
- Change 2: publish the fallback shadow submission gate's counters, which
  already existed in adapter memory and were never exposed.
- Result, and it is a refutation worth having: `SHADOW_GATE bypass=241
  acquire=76 wait=0 high_water=1`. The gate never blocked once. It was the
  leading candidate for the roughly 8.8 ms per submit that the stage partition
  still cannot attribute, and it is now ruled out rather than merely
  unmeasured. The remaining dark stages are pool allocation and zeroing, the
  DMA-buffer fetch, the plan and USC syncs whose walk half is uninstrumented,
  backing prepare, materialize, transport, and the initial `DeviceLock`
  acquire. That last one is now the leading suspect: the submit DDI takes the
  global lock exclusively at entry and the completion worker holds it to retire
  events, so a submit can stall behind exactly the work that would let it
  proceed.
- Submit cost continues to fall: 115,568,624 QPC ticks over 317 submits is
  15.2 ms each, against 16.1 ms on 0.1.720 and 19.2 ms on 0.1.718 at comparable
  points in a boot. `SUBMIT_PERF_WAIT barrier=15890604/218` is 3.04 ms per wait.
- Clean otherwise: `poison=0`, `completion_poison=0`, `ISR entries=3035
  claims=3035` with none unclaimed, `SCANOUT_FULL byte_or=0xff
  nonzero_pages=1450/1450`, `DISPLAY_FIRST_FRAME held=16 forced=2`.
- The app-open blank is unchanged and untouched by this build. `forced=2` is it:
  the bounded gate publishes the never-written primary once per episode. The
  fix cannot come from the UMD side alone, because refusing scanout for
  app-owned chains pushes them to blt-model presents that `AgxwPresent` rejects
  outright, which would black out every application rather than one flip.

## 0.1.722 — scanout seeding, and a 210 KiB byte-at-a-time scrub removed

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz; diagnostics level 1; ABI v110/10168.
- Change 1: `AgxwDisplaySeedScanoutPagesLocked` copies the image currently on
  the panel into a freshly created, never-written primary before it is
  published, behind `AgxwDisplaySeedPolicy` (shipped OFF, set to 1 for this
  boot). It maps source and destination in 64-page windows, copies, and flushes
  the destination for the device before the surface can reach DCP. A seed is
  all-or-nothing: a partial frame reads as corruption, which is worse than a
  missing one.
- Why a knob and not a behaviour: a production miniport seeds nothing. It
  programs the scanout address when told to, and the OS does not ask it to
  display an uncomposed buffer. Whether seeding removes the blank is therefore
  the measurement. If it does, the buffer really is uncomposed and we are being
  asked to show it, which is a modelling difference from a real miniport worth
  chasing. If it does not, the composition is landing in the other storage
  domain -- the hazard `AppleAgxWddmMemory.c` records from 0.1.615, where
  resolving through the VidMm alias copied zero bytes over completed GPU
  output -- and the defect is resolution, not a missing copy.
- Ruled out cheaply before writing any of it: source visibility. If DWM hid the
  source across its chain rebuild, a correct driver would show the old image
  throughout, and our visibility-off path actively blanks while visibility-on
  only sets a flag. But `VIDPN_VISIBILITY on=4 off=2` across an entire boot,
  which is boot-time transitions and not per app open. The theory is dead.
- Also corrected: an earlier claim in this log that Blt support gates the blank
  fix. It does not. `tritonIsDirectScanoutCandidate` already requires the
  allocation to equal the mode size, so a windowed app swapchain can never be a
  scanout candidate and the mode-sized chains are DWM's own. Blt matters for
  legacy bitblt-model apps rendering black; it is orthogonal to this defect.
- Change 2: the submit teardown scrubbed roughly 210 KiB per submission with
  `RtlSecureZeroMemory`, which lowers to a byte-at-a-time volatile loop on this
  target. Every consumer here allocates through `ExAllocatePool2`, which zeroes
  on allocation by contract, so the scrub guaranteed nothing the allocator did
  not. Two buffers were additionally re-zeroed immediately after
  `ExAllocatePool2` had already zeroed them, about 48 KiB of redundant memset
  per submit.
- Hardware result: `DISPLAY_SEED policy=1 seeds=8 pages=11600 failures=0`,
  which is exactly 8 x 1450 pages with no partial or refused seed.
  `DISPLAY_FIRST_FRAME held=128 forced=16`: half the forced publications had a
  displayed surface to copy from and half did not, which is the correct split
  rather than a miss -- early boot has nothing displayed yet.
  `SCANOUT_FULL byte_or=0xff nonzero_pages=1450/1450`, `poison=0`,
  `completion_poison=0`, `ISR entries=6817 claims=6817` with none unclaimed,
  `DISPLAY_SCANOUT presents=129/129 completions=129 abandoned=0`. Submit cost
  15.0 ms across 476 submits, in line with 0.1.721's 15.2 ms.

## 0.1.723 — presentation is the frame-rate limit, measured at 41.6 ms

- Date: 2026-08-21
- Target: J414s, 3024x1964 at 60 Hz; diagnostics level 1; ABI v111/10208.
- Change 1: preallocate the five per-submission buffers. Every submission
  allocated roughly 210 KiB across five pool buffers, had the allocator zero
  all of it, then freed all of it. One set is now preallocated and claimed with
  a CAS; a losing caller falls back to the old pool path rather than waiting,
  so nothing serializes on it.
- Change 2: measure how long `PresentScanout` actually blocks.
- **The measurement is the result.** `PRESENT_SCANOUT ticks=221539778 count=222
  max=2188722`. At 24 MHz that is **41.6 ms of blocking in every present**, with
  a 91.2 ms worst case, against a 16.7 ms frame period. Only one present is
  outstanding at a time (`AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS` is 1), so that
  IS the frame time. Add the 18.3 ms submit and a frame costs about 60 ms,
  which is 16.6 fps, and the operator independently reports the desktop feeling
  like 15 fps or less while noting that applications themselves render quickly.
- This explains why the submit work did not show up as frame rate. Submit cost
  fell from 23.8 ms to 15 ms across 0.1.712 to 0.1.722 and none of it was
  visible, because presentation costs more than twice submission. Rendering was
  never the limit.
- Cause, and it is the same defect already removed from the submit path:
  `PresentScanout` waits for DCP's swap-complete message by polling, and
  `AppleDisplayDcpepPump` sleeps between polls with
  `KeDelayExecutionThread(100 us)`. That runs on the standard kernel timer,
  which fires only on the system clock tick, so a delay shorter than a tick
  rounds up to a whole one. Two or three of those per swap lands precisely on
  41.6 ms. The same function already carries a `KeStallExecutionProcessor` spin
  mode reserved for bring-up, which is evidence the original author hit this.
- Preallocation proof: `SUBMIT_SCRATCH hits=998 misses=0`. Every submission in
  the window claimed the preallocated set and none fell back.
- Otherwise clean: `poison=0`, `completion_poison=0`,
  `DISPLAY_SCANOUT presents=222/222 completions=222 abandoned=0`,
  `SCANOUT_FULL byte_or=0xff nonzero_pages=1450/1450`,
  `DISPLAY_SEED policy=1 seeds=13 pages=18850 failures=0`.
- Operator observation with seeding on, which sharpens the blank diagnosis: the
  panel no longer blanks, it freezes on the last frame for as long as the Start
  menu is open and resumes the instant it closes. The menu is unquestionably
  being composed during that time, so DWM's composition is landing somewhere
  the driver is not scanning out. That is a resolution defect rather than an
  uncomposed buffer, and it matches the hazard `AppleAgxWddmMemory.c` records
  from 0.1.615.

## 0.1.775 -- the vector-46 storm, and why four fixes before it were wrong

Frames are back. The whole outage was ONE bug, and it was not in the swap path.

| | broken (0.1.774) | fixed (0.1.775) |
| --- | --- | --- |
| ISR entries / claims | 446135 / 680 | 12749 / 3979 |
| `ISR_GATE` | mask=0x94 gated=439504 | mask=0x0c gated=1 |
| presents | 1/1, completions=0 | 100/100, completions=100 |
| flip queue | gen 0x04, dequeued 0x01 | gen 0x64 = dequeued = completed |
| TDR / firmware | attempts=1, DOWN=5, poisoned | attempts=0, DOWN=0, clean |
| display seeds | 0 | 1, pages=1450 |

`swap_start` 5.15 us avg, `PresentScanout` 7.74 us avg -- 0.1.770's pushed-A407
numbers intact.

### The bug

Vector 46 is the AGX ASC doorbell, LEVEL triggered, asserted while the I2A FIFO
is non-empty. Failed in-place TDR recovery stops the ASC CPU with the FIFO still
non-empty. `AgxwMailboxReceiveRaw` refuses to read a stopped ASC, so the ISR
drained nothing, claimed nothing, and the line stayed asserted at ~22k/s
forever. The drain site's own comment asserted that such a state "asserts
nothing". That premise was false and it cost the machine.

`AscCpuStarted` is a liveness claim about the FIRMWARE, not about power or
mapping. `PowerDomainsAcquired` and `GpuPower.active` are what make an MMIO read
unsafe, and both are still checked. `AgxwMailboxReceiveForSilence` drops only
the liveness check and discards what it reads.

The submit timeout that fired the TDR was a CONSEQUENCE, not a separate bug: the
DIRQL storm starved the completion DPC. With the drain fixed, `TDR_RECOVERY
attempts=0`.

### Four wrong fixes, and what each cost

Every one shipped with a counter that then proved the code never executed. That
is the only reason the search converged at all.

- 0.1.771, stranded-present synthesis. `SWAP_START_FAIL count=0`. Real latent
  bug, kept; not this one.
- 0.1.772, ISR ring-full drain. `isr_ring_backpressure=0`. The ring never
  filled.
- 0.1.773, gate bounded by ENTRY COUNT. **Bugchecked the machine at boot.** The
  boot handshake holds the gate while the line is asserted, so the ISR is
  re-entered tens of thousands of times per second and blew a 4096 bound in
  under a second, then ate the handshake's own replies.
- 0.1.774, same valve bounded by WALL CLOCK. Correct, and dormant:
  `DISPLAY_ISR_GATE gated=0`.

Two dead ends worth recording so they are not re-run: the ASL's five-vector DCP
block is superseded -- the live node grants only 935, confirmed on the guest as
exactly {46, 935} -- and the failure reproduced after a full VDM power cycle, so
it was never stale coprocessor state.

### The lesson

`ISR_GATE mask=0x94` named the cause exactly, and it was in every capture from
the first one. It went unread for four builds because the probe line was not
printed. Diagnosis was blocked on output formatting, not on evidence.


## 0.1.770 -- A407 swap_start pushed; the present path is fully asynchronous

`SWAP_PHASE start=11318/99/563`, `PRESENT_SCANOUT ticks=16220 count=97 max=654`.
At 24 MHz:

| phase | 0.1.769 | 0.1.770 |
| --- | --- | --- |
| `swap_start` | 11.76 ms | 4.76 us avg, 23.5 us max |
| `PresentScanout` | 12.01 ms | 6.97 us avg, 27.3 us max |

A407 was the last blocking call on the per-present path and it was essentially
all of the cost. `presents=97/97 uncertain=0 completions=97 completed=97
abandoned=0`, `DISPLAY_FLIP completed=0x61 status=0x00000000`,
`FIRMWARE_DOWN count=0 mailbox_poisoned=0 mailbox_overflow=0`.

The obstacle was never the push. A407's reply carries DCP's swap id, and
`PresentScanoutV3` has to return a swap id to its caller before the wire has
answered. The display now mints a monotonic token, returns that, and translates
back at the one point where D589 `swap_complete` arrives
(`AppleDisplaySwapTokenForDcpId`).

Everything needing the real swap id moved into `AppleDisplaySwapStartDone`: the
payload validation, `asi_disp_swap_reserve`, and the A408 push. That is 0.1.761's
lesson applied deliberately -- a push cannot be separated from the consumers of
its reply. Both reply buffers moved into the file-scope submit context, since a
stack buffer is freed before the ACK lands.

`SWAP_PHASE submit=0/0/0` is instrumentation, not a stall: the A408 push now runs
inside the A407 completion and no longer passes the phase counter.
`completions=97 completed=97` is the proof it runs.

## 0.1.809 -- native 120 Hz and cursor succeed; empty-ledger TDR wedges AGX

- Date: 2026-08-23.
- Target: J414s, diagnostics level 2, ABI v127/12472. The signed package was
  live-deployed, followed by one forced shutdown and a cold
  `internal-storage --gpu-initdata` boot. The hardware gate was stopped after
  the panel froze; the machine and SSH remained responsive.
- Native IOMFB mode discovery and application succeeded. D128 returned a
  complete six-mode catalog containing exact 3024x1964 modes: timing id 3 at
  60 Hz and timing id 2 at 120 Hz. The fixed-120 policy selected id 2 with
  timestamps enabled. A412 completed in 1176 ms with core, NTSTATUS, and
  firmware result all zero. The active WDDM mode was 3024x1964 and the driver
  reported 120000 mHz. DCP transport remained exact: A407/A408/D589 were
  548/548/548 with no push, reply, length, token, or overlap failures.
- Hardware cursor result: passed. The operator reported cursor motion as very
  smooth on the panel before the GPU wedge, confirming that pointer movement
  was using the native DCP cursor path rather than waiting on compositor
  presents.
- The display freeze was not a 120 Hz or scanout failure. Before TDR, 163 of
  164 presents completed exactly and the final pending flip was generation
  0xa4 after completed generation 0xa3. Firmware completion progress matched
  on every pipe, there was no GPU fault, and the TDR fence census found zero
  outstanding scheduler fences.
- The preemption path is explicitly ruled out by the full record. Dxgkrnl
  issued four commands and `PreemptDeferredSuccesses=4`; that counter advances
  only after the exact fence/epoch FIFO head is synchronized, its target DPC
  generation is acknowledged, and the head is popped. FIFO depth was zero,
  the transaction was reopened, and scheduler DPC generations matched
  9050/9050. The three tail publications plus one scheduler-worker publication
  account for all four. `PREEMPT_TAIL pending=1` is a last-value boolean sampled
  immediately after the third publication while its DPC was expected, not a
  residual FIFO count.
- The exact TDR trigger is not yet proven. At ResetFromTimeout entry the KMD
  ledger was empty: zero outstanding or notifying fences, all 171 accepted
  hardware submissions completed, all four preempts retired, no reported GPU
  fault, and no residual scheduler DPC generation. The final display flip
  returned `STATUS_DEVICE_BUSY` only after recovery closed the adapter. TDR
  physically stopped the ASC; in-place recovery never observed firmware halt
  after 100000 polls, and the retained full restart reached stage 21
  (`ASC_RESTART_FIRMWARE`) before failing `STATUS_DEVICE_HARDWARE_ERROR`. The
  adapter was intentionally wedged instead of bugchecking Windows:
  `FIRMWARE_DOWN count=5`, `mailbox_poisoned=1`, ISR gate mask `0xd4`.
- The submit work before the wedge still establishes the remaining performance
  target. Across 171 submits the driver spent 6.644 ms/submit total, including
  5.394 ms/submit in final synchronization and 4.265 ms/submit in read-cache
  publication. It cleaned 1,498,661 16-KiB candidates (22.87 GiB total,
  136.94 MiB/submit), of which 91,369 pages were duplicates. The new
  Honeykrisp dirty/conservative BO workset is built and active, but KMD cache
  publication remains the dominant cost.
- Result: negative. Native 120 Hz, the mode transaction, and hardware cursor
  are proven, but the iteration is not stable because dxgkrnl enters TDR after
  the driver's visible work ledgers have already drained. Capture the missing
  scheduler packet/progress identity at the reset boundary, then resume the
  submission-only cache-ownership and idle-efficiency work.

## 0.1.810 -- cumulative Honeykrisp fast paths restore most submit performance

- Date: 2026-08-23.
- Target: J414s, diagnostics level 2, ABI v127/12472. The signed package was
  deployed onto the stopped live GPU node, installed as the sole ranked
  `oem350.inf`, then enabled for the next boot. Windows completed the one-shot
  shutdown in one second, followed by a physical VDM reset and cold
  `internal-storage --gpu-initdata` boot. The hardware gate stopped at the
  first panel freeze, within two minutes of desktop entry.
- 0.1.810 restores native D3DKMT timelines (`53dc7f7255a`) and lazy
  driver-owned Honeykrisp image-plane mapping (`4ca9d22d13f`) on top of
  0.1.809's exact dirty/conservative worksets. These are previously accepted
  optimizations that the 0.1.809 Honeykrisp branch had accidentally forked
  before. The package also includes the already-staged Triton/DXVK bundle.
- Performance result: positive. Across 153 completed submissions, total
  SubmitCommand CPU time was 1.697 ms/submit, final synchronization was
  0.935 ms/submit, and direct read-cache publication was 0.764 ms/submit.
  Final synchronization considered 210,175 16-KiB candidates, 21.46 MiB per
  submit, including 11,707 duplicates. Against 0.1.809, this is 84.3% less
  candidate traffic, 74.5% lower total submit cost, 82.7% lower final-sync
  cost, and 82.1% lower read-publication cost. The restored optimizations
  remain enabled by default.
- Stability result: negative. The panel froze while the operator continuously
  moved the hardware cursor after desktop entry. This does not identify a
  cursor transaction failure: all 334 cursor-origin DCP transactions retired,
  DCP depth was zero, all 494 A407/A408/D589 transactions matched, and there
  were zero push, reply, token, length, overlap, or event-queue errors.
- The same empty-ledger TDR recurred. All 153 accepted hardware submissions
  completed; six of six preempts retired; outstanding/notifying fence census
  was zero; no GPU fault was reported; and scheduler-DPC generations matched
  7972/7972. Recovery again failed at stage 21 with `0xc0000483`, firmware-down
  reached five, and the mailbox was poisoned. DWM then faulted once in
  `udwm.dll` with `0xc00001ad` and restarted.
- Cursor motion remains a plausible amplifier rather than the corrupting
  operation. The shared WDDM DPC currently queues mailbox work after display
  and cursor completions even without a mailbox reason. The failed boot
  recorded 7,972 scheduler-DPC generations and 13,154 mailbox drains for only
  153 GPU submissions. Reason-gate that work before another cursor-heavy gate.
- Package SHA-256: KMD
  `6EAEAAC3BE0208F69F22304B843B7F8B77F6D64447364A9323C0E079E5DF8A29`;
  Honeykrisp
  `9BA2BF0B8A002DCC0D58BE25D21715652F550898CEFD0457449E14B16894855C`;
  Triton
  `743AD4AFF56B349B1B24CC0CA8CF8B287A11BF86AE8D5881DFD670C73BB91244`;
  DXVK D3D11
  `DF446872928D43F774806621147EA4E3C25A59462FC0472AF45A1B0943692DFB`;
  DXVK DXGI
  `DA7206EB4A0155A6A9637934AB71DE8993D92C975E9363D52985DEF17D404D1C`.
  Evidence is under `build/gputriage/cumulative-hk-810/`.

## 0.1.811 -- demand-gate shared DPC; real firmware doorbell storm remains

- Date: 2026-08-23.
- Target: J414s, diagnostics level 2, ABI v127/12472. The package was installed
  as the sole ranked `oem348.inf`, followed by a one-shot shutdown that
  completed in one second, a physical VDM reset, and a cold
  `internal-storage --gpu-initdata` boot. The gate stopped at the first panel
  freeze within two minutes of desktop entry.
- The shared outer WDDM DPC now services display/flip producers, snapshots the
  scheduler request generation, then queues the AGX mailbox worker only if its
  raw ring is nonempty. Because the ISR publishes payload and tail before it
  advances that generation, work is either visible to this pass or forces the
  next. Empty application drains with zero accepted submissions return before
  the owner CAS. The full normal/sanitized host suite and ARM64 `/W4 /WX`,
  code-generation, queue/TDR/linked-stack, package, catalog, and signature
  gates passed.
- Stability result: negative. Cursor hover feedback initially worked, then
  composition froze again. All 453 cursor-origin transactions completed;
  DCP A407/A408/D589 were exactly 623/623/623 with no push, reply, length,
  token, overlap, or event-queue failures. This rules out cursor-plane
  corruption and preserves the hardware cursor path.
- The same empty-ledger TDR recurred after all 178 accepted submissions and
  all three preempts retired. Outstanding/notifying fences were zero, no GPU
  fault was reported, and scheduler generations matched 9687/9687. Recovery
  again failed at stage 21 with `0xc0000483`, firmware-down reached five, and
  the mailbox was poisoned.
- The demand gate removed a false producer but did not remove the dominant
  load: 178 submits produced 9,687 scheduler-DPC generations, 14,123
  application-doorbell drains, and 35,011 message-zero ISR receipts. Aurora
  publishes Event, six FWLog, KTrace, and Stats rings but drains only Event;
  Asahi drains FWLog/KTrace/Stats/Event for every firmware doorbell. Instrument
  and then advance those exact auxiliary rings in Asahi order.
- Performance stayed near 0.1.810: 1.622 ms total SubmitCommand,
  0.903 ms final synchronization, 0.736 ms direct read publication, and
  21.17 MiB candidates per submit. The remaining submission cost is being
  developed independently from this stability fix.
- Package SHA-256: KMD
  `CA9BBC8AFD183CD73C23A6FE915914328CFFC4D64BC5E06C88D5944D58EBE5F2`;
  Honeykrisp
  `4970212ADD67C245CB8C75F96CD907F3DF4C5C9BAAD653B1C6B2B0BEDD9B5E`;
  Triton
  `763541395297ECBB54D6C92D53348688F87B62C393A75331AECA13E4226B3906`;
  DXVK D3D11
  `AFE1D5F879EAC3710927EDEBD92DD0CD8294898752E0B688AA7FC6FA417915C7`;
  DXVK DXGI
  `CDBB4B9CE1E44C57837EE28F7B976315BBCC1C562E196E8F9AA712D5ABD5A3B3`.
  Evidence is under `build/gputriage/dpc-demand-811/`.

## 0.1.812 -- drain auxiliary RX rings; redundant doorbells remain

- Date: 2026-08-23.
- Target: J414s, diagnostics level 2, ABI v128/12536. The signed package was
  installed as the sole ranked `oem350.inf`. The live node was disabled for
  deployment, left enabled for the next boot, shut down once, and cold-booted
  with `internal-storage --gpu-initdata`. The loaded SYS hash matched the
  package exactly.
- FWLog, KTrace, and Stats now drain before Event on each validated firmware
  RX doorbell, matching Asahi's order. The driver validates all eight cursor
  pairs before the first AP-owned `rptr` update. CHANNEL_SHARED must be
  `MmNonCached`; the hot path copies no payload and performs no whole-mapping
  cache flush. The full normal/sanitized host suite passed, including 703
  completion checks, as did ARM64 `/W4 /WX`, packed-store code generation,
  queue/TDR/linked-stack, catalog, signature, and package verification.
- Stability result: negative. Taskbar hover feedback was not visible during
  this boot. DWM faulted once in `udwm.dll` with `0xc00001ad`, restarted, and
  the GPU reached the same empty-ledger TDR after all 165 submissions retired.
  Recovery failed at stage 21 with `0xc0000483`; firmware-down reached five
  and the mailbox was poisoned.
- The auxiliary-ring hypothesis is disproven as the freeze's root cause.
  The driver discarded 5,728 Stats messages and no FWLog or KTrace messages,
  but the interrupt load remained. Of 7,857 auxiliary drain calls, 7,648
  found every auxiliary ring empty. These 97.3% redundant firmware-doorbell
  passes each repeated worker admission, DeviceLock acquisition, auxiliary
  cursor scans, and Event drain. A captured prefix of identical RX doorbells
  can be validated, serviced once, and committed as one notification batch;
  entries published after the captured tail remain pending.
- Submission work remained expensive under the interrupt load: 2.287 ms total
  SubmitCommand, 1.016 ms final synchronization, 0.688 ms direct read flush,
  0.169 ms final direct publication, and 21.13 MiB candidates per submit.
- Package SHA-256: KMD
  `4239DFCC725D2503124D403FDE7DCDEA507CE8CBB7DEEB1C03CDCCC844482243`;
  Honeykrisp
  `834F10DEE706C6E4D688527865D73F6B0D9A95F832ECE21DFD67E6D9C825DEAD`;
  Triton
  `ACDF6DBF908640B8ABA4C97A9F3B30A37F5E48F9C3BADC2FA51B567630714726`;
  DXVK D3D11
  `0F9787658A65C01539F6396B7985D980C1D3E4F9BEF1F8276C1DB432A565B772`;
  DXVK DXGI
  `5C7E275C96C2EC23EC2178FAB14FA5D6B6230C01824259E649922B25E61858D5`.

## 0.1.813 -- preemption timing disproves a late terminal

- Date: 2026-08-23.
- Target: J414s, native 120 Hz, diagnostics level 2, ABI v129/12608. The
  signed package was installed as the sole ranked `oem348.inf`, version
  `0.1.813.0`, by disabling the live node for deployment and enabling it for
  the next boot. Windows completed a one-shot shutdown, followed by a physical
  VDM reset and cold `internal-storage --gpu-initdata` boot. The hardware gate
  ended at the reproduced freeze within two minutes.
- The driver now timestamps the latest exact preemption fence and epoch at
  `DxgkDdiPreemptCommand`, synchronized `DMA_PREEMPTED` notification, bound
  scheduler-DPC acknowledgement, and FIFO retirement. It also timestamps the
  latest accepted GPU completion and `ResetFromTimeout` entry. Each FIFO entry
  retains its own command QPC, preventing an older terminal from being
  attributed to a newer command. Normal and ASan/UBSan host suites, strict
  ARM64 `/O2 /W4 /WX`, packed-store code generation, queue/TDR/linked-stack,
  catalog, signature, and package gates passed.
- Hardware result: negative stability, positive root-cause exclusion. The
  desktop first stopped updating hover feedback while the independent DCP
  hardware cursor remained smooth; less than one second later the cursor also
  froze when timeout recovery stopped and poisoned the complete adapter. All
  194 accepted GPU submissions completed, scheduler fence 241 was reported,
  all seven preemption transactions retired, the timeout fence census was
  empty, and scheduler-DPC generations matched `18917/18917`.
- Late preemption is disproven. The last preemption command/notify/DPC/retire
  QPCs were `665082529/665108052/665108301/665108775` at 24 MHz: 1.063 ms to
  notify, 1.074 ms to the acknowledged DPC, and 1.094 ms to exact retirement.
  The maximum observed command-to-notify and command-to-retire latencies were
  1.396 ms and 1.432 ms. `ResetFromTimeout` entered 100.051 seconds after that
  transaction, not at its deadline.
- The reset instead entered only 2,107,539 ticks, or 87.814 ms, after the last
  valid GPU completion notification. No `PreemptCommand`, `QueryEngineStatus`,
  GPU fault, completion owner, accepted submission, publication owner, legacy
  terminal, or scheduler-DPC generation remained at the reset boundary. The
  extra 12 `DxgkCbNotifyDpc` calls exactly equal the generation-loop reruns and
  local dxgkrnl contract analysis found no one-call restriction.
- DWM again logged `D3DERR_DEVICELOST` from Honeykrisp allocation/mapping after
  the reset, then terminated in `udwm.dll` with
  `STATUS_FATAL_MEMORY_EXHAUSTION`; KMD allocation failure remained zero and
  the backing pools had headroom. This remains a downstream device-loss
  symptom rather than physical or KMD memory exhaustion.
- Verdict: keep the v129 evidence and reject late AGX preemption as this hang's
  root cause. The next capture must record dxgkrnl GPU/desktop-composition ETW
  plus the exact scheduler submission and notification identities to identify
  which OS-owned packet or progress object caused a reset despite the empty
  KMD ledger.
- Preserved evidence: `build/gputriage/registry-813-hang/` and
  `build/gputriage/logs-20260823-042211/`.
- Package SHA-256: KMD
  `83A76746A9842989682949070548B21AD0921BFC6419CFD030F9B2D995199F74`;
  Honeykrisp
  `FFEC7C598D0E283DCBAC8DDD01A0AAE77A9B491A61952BAB03FCF35070DE3056`;
  Triton
  `4C4B04ABE8394011314F701FCDD14442051E15A6924C965A7277E2AE4EC4A33F`;
  DXVK D3D11
  `D47C160D38A7FA531221DFC3815CBCD6562571B5CFA8DBDA115ABC70973BC5E3`;
  DXVK DXGI
  `6A0366D59DC3AE9937930367B6DDB9F6598C30B2B93DFF2ECA8DB871295E439A`.

## 0.1.814 -- cache-qualified direct publication; cursor hang unchanged

- Date: 2026-08-23.
- Target: J414s, native 120 Hz, diagnostics level 1, ABI v130/12712. The
  signed package was installed as the sole ranked `oem350.inf`, version
  `0.1.814.0`, by disabling the live node for deployment and enabling it for
  the next boot. Windows completed a one-shot shutdown, followed by a physical
  VDM reset and cold `internal-storage --gpu-initdata` boot.
- Paging now maintains a generation-qualified direct-binding registry keyed by
  VM/root, GPU VA, mapping generation, source PFN, and CPU cache class. Final
  synchronization uses that provenance to publish proven WC pages with store
  ordering instead of data-cache cleaning, while WB, stale, aliased, or unknown
  pages retain the conservative clean path. Normal and ASan/UBSan host suites,
  strict ARM64 `/O2 /W4 /WX`, packed-store code generation, queue/TDR/linked-
  stack, catalog, signature, and package gates passed.
- Hardware result: the optimization is correct but not yet a major performance
  win. Across 654,056 registry lookups there were zero missing, stale, or
  conflicting bindings and zero publication failures. Only 45,155 lookups
  (6.9%) were WC; 608,901 (93.1%) remained WB. WC publication ran on all 463
  synchronized submissions and physical-page deduplication removed 66,403 of
  653,585 direct candidates.
- The measured workload averaged 2.983 ms per `SubmitCommand`, 1.734 ms in
  final synchronization, 0.917 ms in direct read flushing, and 0.254 ms in
  direct-page publication. The provenance registry stays enabled by default,
  but the dominant optimization target is now the false/conservative WB
  population and its whole-range publication, not the proven WC path.
- Stability result: negative. After initially stable desktop use, physical
  cursor motion reproduced the freeze. All 463 submissions completed, the
  timeout fence census was empty, no accepted or publishing work remained, all
  nine preemptions retired, and scheduler-DPC generations matched
  `28205/28205`. `ResetFromTimeout` entered only 690,411 ticks, or 28.767 ms,
  after the latest valid GPU completion, then recovery failed at stage 21 with
  `0xc0000483` and poisoned the adapter.
- Cursor traffic is now the controlled trigger, while the DCP transport itself
  remained internally exact: 1,067 cursor-origin and 312 primary-origin
  transactions contributed to 1,384 matched A407/A408/D589 operations with
  zero push, reply, token, length, overlap, or event-queue failures. This is
  consistent with the hardware-cursor path violating WDDM's independence
  requirement by synchronously sharing the global DCP transaction path, not
  with an AGX submission or preemption failure. The next gate removes hardware
  cursor advertisement so Windows uses its software cursor, without removing
  the retained WC optimization.
- Preserved evidence: `build/gputriage/registry-814-hang/`.
- Package SHA-256: KMD
  `B4BCAECFB6560F2D77A8861FE84B514B84F8FB38DCDE7A51BF76B157B64FE139`;
  INF
  `630AA9761A6F94EC932849275A21B60C065AEA18B2AB7EAC23898BC3A60B05F5`;
  CAT
  `F7453852A30E08AB15C93B62489883CC03A565DAE912EBF8BF9637323E52D340`;
  Honeykrisp
  `FBD2403306296B63D1A8EB26AA80CC4D68AAF23A2442A414E19DB6454E15FF11`;
  Triton
  `2C82E9F0A904AD7B21C77B2690B7274C565B0DAA2E14393A7BAD482B68D9AAE1`;
  DXVK D3D11
  `1776EBE3158F55135D40BB3AD5EFAE976EE242D47D23C009A1FC420D62C8E975`;
  DXVK DXGI
  `BC3D8C20838E082B909928BDCE87970AC079A1D8FFA88941666798AA26B2EC32`.

## 0.1.815 -- combined submit fast paths reject first real render

- Date: 2026-08-23.
- Target: J414s, native 120 Hz, diagnostics level 2, ABI v131/12752. The
  signed package was installed as the sole ranked `oem348.inf`, version
  `0.1.815.0`, by disabling the live GPU node for deployment and enabling it
  for the next boot. Windows completed a one-shot shutdown followed by a
  physical VDM reset and cold `internal-storage --gpu-initdata` boot.
- This iteration combined the Honeykrisp WC-first clean-vector publisher,
  validation-only v5 derived-input synchronization, same-submit shadow-copy
  deduplication, exact-range global heap publication, real-size materializer
  clearing, scheduler notification demand gating, and the isolated hardware
  cursor transaction path. Normal and ASan/UBSan host suites, strict ARM64
  `/O2 /W4 /WX`, packed-store code generation, queue/TDR/linked-stack,
  catalog, signature, and package gates passed.
- Hardware result: negative. LogonUI never produced an advancing frame. The
  first 47 SubmitCommand DDI entries were CDD/scheduler fast-path packets; the
  first real render was entry 48, fence 49. It failed synchronously at submit
  publication stage 25 with `STATUS_DEVICE_CONFIGURATION_ERROR`
  (`0xc0000182`), and every later render failed at the same boundary. No failed
  submission reached queue arm or transport (`SUBMIT_TRANSPORT attempts=0`).
- Root cause is exact and belongs to the new global exact-range cleaner. The
  global AGX command heaps reserve objects at 0x80-byte alignment, including a
  fragment microsequence at block base + 0x80 after the 0x40-byte internal
  barrier. `AgxwQueueFlushSubmissionTransactionLocked` passed that valid
  object to `agxw_native_page_span`, whose aligned-span contract rejects any
  allocation DVA not aligned to the 0x4000-byte native page. The cleaner's
  comment promised outward rounding, but its helper rejected the shared
  leading page and stage 25 propagated the configuration error.
- Display and DCP were downstream and internally exact: V3 presents,
  callbacks, A407/A408/D589 completions, and the nonzero CDD primary all
  advanced while the same last frame was repeatedly scanned out. Cursor-origin
  DCP starts remained zero; the cursor rewrite is excluded as the no-LogonUI
  root cause. The completion worker's later `STATUS_DEVICE_NOT_READY` was its
  ordinary no-published-work/queue default after render admission stopped, not
  the initiating failure.
- The retained correction is to cover every 16-KiB native page intersected by
  an arbitrarily 0x80-aligned global object: floor the block-relative start,
  ceil the validated exclusive end, and let the existing flush run deduplicate
  shared boundary pages. The strict aligned helper remains in use for VM heaps.
- Package SHA-256: KMD
  `7A332364E5284CF2BD76DCF0C05A8DA7D4E90BBEE0397A1AB2BCA6835CF2015F`;
  INF
  `D49E5B620D0A06BECF616227E1E62F3DCB1E5B218413C782099D2610AAC65E68`;
  CAT
  `7E876133000037DE2253747415775BA230EB1085CC55D934E5963E42BF000899`;
  Honeykrisp
  `8D463F5F8603FE5B1AE7E0001452612883631361316F72FC92672B4A99849F15`;
  Triton
  `2BF551115F2A971836FC0F74D7D76A89B3FB4F1B3105869526C2D55486A49A87`;
  DXVK D3D11
  `A9BC56C2A83F50E42CC5D35152048CF10E625BA9D5CF6B152526EAB1A9387DAA`;
  DXVK DXGI
  `4C450251EB5575E683474573A11EB9E4AA607EC4D106A8BC30EC42BE743E2DF4`.

## 0.1.816 -- unaligned global-heap page cover restores rendering

- Date: 2026-08-23.
- Target: J414s, native 120 Hz, diagnostics level 2, ABI v131/12752. The
  signed package was installed live as the sole ranked `oem350.inf`, version
  `0.1.816.0`, after stopping the GPU node. The next-boot enable flag was
  written and flushed, Windows received one bounded shutdown request, and its
  shutdown wedge was replaced by the physical VDM reset and cold
  `internal-storage --gpu-initdata` boot. No no-GPU boot occurred.
- The exact-range global publisher now uses a distinct native-page cover for
  0x80-aligned command-heap objects. It floors the validated block-relative
  start and ceils the exclusive end, so shared leading/trailing 16-KiB pages
  are cleaned and deduplicated. The strict aligned-span helper remains
  unchanged for VM heaps. Semantic tests cover block+0x80 objects contained in
  one page and crossing two pages. Full WDDM normal and ASan/UBSan suites,
  AppleDisplay normal and sanitizer suites, strict ARM64 `/O2 /W4 /WX`,
  packed-store code generation, queue/TDR/linked-stack, catalog, signature,
  and package verification passed.
- Hardware result: positive for the stage-25 correction. The desktop reached
  responsive DWM and Explorer at native 120 Hz. The bounded capture reached
  2,193/2,193 successful SubmitCommand entries, 2,132 real submit
  synchronizations, and fence 2,194 with zero DDI failures, zero firmware-down,
  zero mailbox/queue poison, and successful transport commitment. DCP had
  exact A407/A408/D589 completion accounting and scanout presentation continued
  without abandonment. The deterministic entry-48 `0xc0000182` failure from
  0.1.815 is eliminated.
- Performance remains incomplete. The capture averaged about 2.79 ms in final
  synchronization and cleaned roughly 1,606 direct native pages per submit.
  Only 11 allocation-shadow pages were actually copied across all 2,132
  synchronized submits, so submit shadow copying is no longer the dominant
  bandwidth cost. The remaining priority is direct-page publication plus
  repeated retention/translation work, followed by the full-primary fallback
  traffic tracked separately from submit synchronization.
- Extended stability result: negative. With Steam foregrounded while a game
  downloaded, cursor motion became visibly less smooth under the modest GPU
  load. Sustained physical cursor motion then reproduced the whole-desktop
  hang and the guest stopped answering SSH and ICMP. A physical reset was
  issued before the hypervisor CPU-state capture, so this occurrence does not
  have a trustworthy terminal stack or live paging record and must not be
  assigned to a specific lock or worker from post-reset counters. Windows did
  not persist a new bugcheck for this occurrence. The hardware-cursor path is
  therefore still rejected as stable even though the 0.1.816 submit path and
  its bounded rendering gate passed.
- Exact reproduction after the premature-reset occurrence: negative, with the
  terminal state preserved before reset. At the visible freeze, all 6,820
  SubmitCommand entries had succeeded, completion fence 6,821 had been
  reported, and the TDR fence census contained zero outstanding or notifying
  slots. DCP transport was also exact: 16,272 A407 sends, A408 replies, and
  D589 doorbells, with zero overlap, context/token overwrite, or dropped
  completion. Cursor traffic nevertheless issued 11,327 full atomic DCP swaps
  against 4,940 primary swaps. Dxgkrnl invoked ResetFromTimeout only
  21,294,363 ticks at 24 MHz (0.887 s) after the last valid GPU completion.
  Recovery then exhausted 100,000 polls at stage 21 because the requested
  queue boundary did not exist (`STATUS_NOT_FOUND`), returned
  `STATUS_DEVICE_HARDWARE_ERROR`, poisoned firmware/completion state, and
  disabled vblank. The preserved CPU-3 context stopped in
  `KeBugCheck2 -> xHalHaltSystem`; its saved bugcheck code was `0xC8`
  (`IRQL_UNEXPECTED_VALUE`). This rules out a stuck AGX submission or a lost
  DCP reply for this occurrence. The remaining cursor-load failure is a false
  scheduler timeout/progress-accounting problem followed by a recovery path
  that incorrectly treats an already-idle queue with no boundary as fatal.
- Preserved exact evidence:
  `build/gputriage/816-steam-cursor-lag-20260823-064908.txt`,
  `build/gputriage/816-cursor-hang-live-20260823-065124.txt`, and
  `build/gputriage/hv-state-816-cursor-hang-paused-20260823-065301.txt`.
- Package SHA-256: KMD
  `8D75D49557EBFFD81B8677BC443AA38BFC346B94561D02F06D5E2B992E0C167B`;
  INF
  `F61B53B0E893AE9895C999B7F06FB19B0E3AE8F5511F144A44DA985CF3C9FF3B`;
  CAT
  `3AFF47C0CF9153BE073B209D66F5675B133E06615DFD1BF81EE280B04BD9A15C`;
  Honeykrisp
  `94F64DE61D88CC3615EBDF936DE56353FE5358274A4F43A75870AE65515557D8`;
  Triton
  `FEAED2D6B342356EE491D0FD7A03EC0B082AB8C5044373184587AAF1014D9274`;
  DXVK D3D11
  `88AEC3B8BFFC3EC12C97A26D7E7D408480FF6F21FA3221A6116052EE29B8DBE3`;
  DXVK DXGI
  `AAE0B493281BC65AAA511798039605EDEBF5805E2B4C12A112ACFE4C46DB5EA4`.

## 0.1.817 -- multi-window UAT reuse works; owner hash and timeout remain

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v132/12824.
  The signed package was installed live after stopping the GPU node, clearing
  and flushing next-boot `ConfigFlags`, and purging 0.1.816. One bounded
  shutdown attempt was followed by a physical VDM reset and cold
  `internal-storage --gpu-initdata` boot. No no-GPU boot occurred. The boot
  selected sole-ranked `oem348.inf`, version `0.1.817.0`, and reached
  `CM_PROB_NONE`. The guest had 91.6 GiB free after stale Aurora artifact
  cleanup, so the preceding zero-free-space environment was not present.
- Change: retain one sixteen-entry direct-mapped cache of exact
  TTBAT/context/L3-window identities across the complete DeviceLock-held
  backing-retention phase. A hit still rereads the live L3 leaf. Also cache
  generation-qualified shadow-owner lookup results in a bounded per-submit
  table while retaining a real allocation reference on every use. Mapping
  generation and owner-record generation are revalidated; lock-drop rebuilds
  start a new epoch.
- Verification before deployment: full WDDM normal and ASan/UBSan suites,
  standalone UAT tests, strict ARM64 `/O2 /W4 /WX`, packed-store code
  generation, queue/TDR/linked-stack gates, diagnostics probe build, package
  completeness, catalog, signature, and shipped-artifact verification passed.
- Hardware performance result: useful but incomplete. Immediately before the
  terminal failure, all 775 SubmitCommand DDI entries had succeeded, 718 real
  GPU submissions had completed through fence 776, and there were zero
  outstanding/notifying fence slots, queue poison, firmware-down events, or
  DCP completion mismatches. The sixteen-window UAT cache recorded 3,645,377
  hits versus 4,217 misses (99.88%). Total submit CPU time was 58,850,527 ticks
  at 24 MHz across 729 calls (3.364 ms/call); final synchronization was
  29,926,555 ticks across 718 submits (1.737 ms/submit). The preceding 0.1.816
  Steam/cursor capture measured 3.819 ms/call and 2.869 ms final-sync, so the
  direction is favorable, but the workloads were not identical enough to call
  the difference a controlled A/B. The user still observed inadequate desktop
  smoothness.
- The owner table is rejected as a performance mechanism. It recorded only
  6,935 hits against 2,480,837 misses and 1,244,023 saturated publications.
  That sub-percent reuse cannot repay hashing every physical lookup. Keep the
  UAT upper-walk cache, remove the owner hash in the next iteration, and return
  ownership resolution to the exact registry path.
- The attempted 120-frame triangle bracket is invalid as a renderer result:
  the interactive process returned D3D11 device-creation error `0x887a002d`.
  Its synthetic 92.45-fps arithmetic is not GPU evidence and is rejected.
- Hardware stability result: negative. After Steam had been open for the
  bounded capture, the display and network became unreachable. The preserved
  hypervisor state again placed CPU 3 in `KeBugCheck2 -> xHalHaltSystem`, with
  saved bugcheck code `0xC8` (`IRQL_UNEXPECTED_VALUE`). This reproduces the
  0.1.816 stop class after a live record containing no unfinished GPU or DCP
  work. It does not implicate the UAT cache. The separately developed scheduler
  fix must remove display service-only `DxgkCbNotifyDpc` calls that lack a
  matching `DxgkCbNotifyInterrupt`, then hardware must prove the timeout gone.
- Preserved evidence:
  `build/gputriage/bench-tri120-before.txt`,
  `build/gputriage/bench-tri120-after.txt`, and
  `build/gputriage/bench-tri120-delta.txt`. The exact CPU state was captured
  before reset; the concise terminal facts above are the append-only record.
- Package SHA-256: KMD
  `D42B0693A89E72DA4D0FDFFAEB49C1410D967611DB5E4092726334D07A8AD2C8`;
  INF
  `B879C8259C49A07E94B4E37CAC305819D88CAF6006761A3886B26F11486BBC05`;
  CAT
  `AAC6435162EBE647359474BBFDD96EA7E4F9B1CC0B8090D9A8D954F1C14DE9AA`;
  Honeykrisp
  `203AC23C8C82407ADB2D180CD83E6D6F279BFE595E1B71AF00919AB8E7D945BC`;
  Triton
  `A19A908A2A6D2BB42599368876262AE05A544809995C871E9912D4E324C72406`;
  DXVK D3D11
  `A5B022BD92B4F6315D68B55FC5AEAD480E1B4C24C164CE26A172E035BCFC8B6F`;
  DXVK DXGI
  `B6980617B35D7EAC3AAD9AAC87F1CD2F8EA755BC12E353589982D473470AE53D`.

## 0.1.818 -- display DPC pairing corrected; independent C8 remains

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v132/12824.
  The signed package was installed after stopping the live GPU, clearing and
  flushing `ConfigFlags`, and purging 0.1.817. One bounded shutdown attempt
  was followed by a physical VDM reset and cold
  `internal-storage --gpu-initdata` boot. No no-GPU boot occurred. The boot
  selected sole-ranked `oem351.inf`, version `0.1.818.0`, and reached
  `CM_PROB_NONE` with 98.24 GB free.
- Change: four producers which publish only driver-private display work now
  request a service DPC without creating a scheduler notification obligation:
  DCP present completion, MPO plane disable, BLT flip, and source-address
  publication. The two display paths which successfully report a real MPO or
  VSync interrupt retain the notifying DPC path.
- Verification before deployment: full WDDM and AppleDisplay normal plus
  ASan/UBSan suites, strict ARM64 `/O2 /W4 /WX`, packed-store code generation,
  queue/TDR/linked-stack gates, package completeness, catalog coverage,
  signatures, and shipped-artifact verification passed.
- DPC-contract result: positive. During the 88-second Steam plus continuous
  cursor bracket, scheduler DPC request and acknowledgement generations both
  advanced by 49,069 and drained exactly at 54,837 with no active owner. The
  notifying count advanced by 21,226, closely accounting for 18,882 reported
  VSync interrupts, 2,355 terminal notifications, and the small legacy/preempt
  remainder instead of also tracking the 2,282 private display completions and
  2,282 source-address publications. All 2,360 SubmitCommand entries succeeded;
  2,282 DCP transactions completed exactly through A407, A408, and D589; all
  display slots drained; and the last live snapshot had zero TDR attempts,
  outstanding/notifying fences, firmware-down events, poison, or DCP mismatch.
- Performance result: still inadequate. The controlled bracket delivered only
  25.93 presents and exact completions per second. Total SubmitCommand CPU time
  was 257,238,195 ticks at 24 MHz over 2,360 calls, or 4.542 ms/call. Final
  synchronization consumed 206,024,037 ticks over 2,353 real submits, or
  3.648 ms/submit. The clean/declared path remains dominant; this iteration was
  a scheduler-contract correction, not a submit-cost improvement.
- Stability result: negative. Immediately after the clean after-probe, SSH and
  the desktop became unreachable. Hypervisor state was captured before reset.
  CPU 9 was in `KeBugCheck2 -> xHalHaltSystem` with saved `x21=0xc8`
  (`IRQL_UNEXPECTED_VALUE`); the interrupted stack contained
  `AppleAgxWddm.sys+0x3be24` followed by `dxgmms2`. The exact 0.1.818 map places
  that RVA at `AgxwGetAllocationBindingIdentityLocked+0x34`. Because the
  seconds-earlier snapshot had no timeout or unfinished GPU/display work, this
  C8 is independent of the removed false NotifyDpc obligations and must be
  debugged as an IRQL/interrupt-return failure. The valid pairing fix remains.
- Preserved evidence: `build/gputriage/818-before.txt`,
  `build/gputriage/818-after.txt`, `build/gputriage/818-delta.txt`,
  `build/gputriage/hv-state-818-steam-cursor-c8.txt`,
  `build/gputriage/hv-cpu-states-818-steam-cursor-c8.json`, and
  `build/gputriage/hv-cpu9-818-steam-cursor-c8.json`.
- Package SHA-256: KMD
  `3F5686AB92418163BFAADAA30F71FAFC63C9C92CE3FB8C7FDF5F923137F102C3`;
  INF
  `7EC2DA554E066AE0234F845B83EFFC83765FC34B54D96C567425268522B0F3E3`;
  CAT
  `72258FDBF724C388EF5C9C25D59152E92209ED04F9E85BA3653F8C6E7738FD82`;
  Honeykrisp
  `3DDA2D04AD2B431E472E7879471B19699557B8D45999261F80DA968140F6EB27`;
  Triton
  `BEF5F1530CD68B677A34D5D64C417225111E96A0BBA40B2E828A90ED3F6791B2`;
  DXVK D3D11
  `971CE66998F94C7F78E1834038BD37B9154E3CE761FAC86A844241BABC4699A9`;
  DXVK DXGI
  `5A1B73A4334929307FF960D297E5B91F2A864BF3F715CF6562454527912889EF`.

## 0.1.819 -- negotiated WC release removes broadcast IPIs; CPU 8 clock stalls

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 1, ABI v133/12840.
  The paired Honeykrisp and KMD package was installed live after disabling the
  GPU, clearing and flushing `ConfigFlags`, and purging 0.1.818. A bounded
  shutdown request wedged, so the guest received a physical VDM reset and a
  cold `internal-storage --gpu-initdata` boot. No no-GPU boot occurred. The
  boot selected sole-ranked `oem352.inf`, version `0.1.819.0`, reached
  `CM_PROB_NONE`, and entered a responsive 120 Hz desktop.
- Change: Honeykrisp v5 now publishes an exact `HOST_WRITES_RELEASED` contract.
  It completes all producer work, issues the ARM64 system memory barrier, and
  then calls `D3DKMTSubmitCommand`. KMD accepts the proof only on a validated
  v5 complete read/clean set. Proven submissions use one local write-buffer
  drain and memory barrier; legacy, foreign, and unproven submissions retain
  the all-processor fallback. Separate counters make the two paths auditable.
  Honeykrisp commit `4eae218daecdbfd9c8f90e6381cf9bba28a73985` and KMD
  commit `007d809d` are the exact paired sources.
- Verification before deployment: Honeykrisp's 9,692 behavioral checks,
  ASan/UBSan and scanout suites, ARM64/x64 D3DKMT ABI checks, the WDDM normal
  and sanitizer suites, 455 compiled contract checks, strict ARM64
  `/O2 /W4 /WX`, packed-store, stack, PE, package, catalog, signature, and
  shipped-artifact gates passed. ARM64 object code contains `dmb sy`
  immediately before Honeykrisp's SubmitCommand call. KMD object code contains
  the local flush plus `dmb sy`; `KeIpiGenericCall` remains reachable only from
  the compatibility fallback.
- Publication result: positive and exact. A successful Steam plus interactive
  cursor capture recorded 1,571 real synchronized submissions. The local WC
  counter advanced by 1,562 and the broadcast counter remained zero. This
  removes the 0.1.818 workload's 2,346 per-submit all-processor rendezvous and
  approximately 21,114 remote Fast-IPI deliveries without weakening the
  fallback contract.
- Performance result: useful but still inadequate. In the loaded capture,
  1,580 SubmitCommand calls averaged 3.915 ms and 1,571 final synchronizations
  averaged 3.317 ms. The comparable 0.1.818 Steam/cursor capture measured
  4.542 ms and 3.648 ms respectively; diagnostics level and interval differ,
  so the 13.8% total and 9.1% final-sync reductions are directional, not a
  strict A/B. Direct publication fell from 0.209 to 0.149 ms per submit.
  Declared read synchronization now dominates at 2.815 ms, including 1.914 ms
  in direct-page cache cleaning. It visited 5,538,153 unique 16-KiB pages and
  cleaned 5,505,721 across the capture, about 55 MiB per submit. Plan
  validation remains 0.338 ms; backing retention 0.383 ms; materialization
  0.099 ms; VM publication 0.103 ms.
- Display and GPU completion remained exact in the last clean record: 1,517
  presents produced 1,517 scanout completions, A407/A408/D589 counts matched,
  all SubmitCommand entries succeeded, and there were zero TDR attempts,
  outstanding fences, GPU fault reports, firmware-down events, poison, or DCP
  mismatch.
- Stability result: negative. An approximately 105-second bounded Steam plus
  continuous-cursor task left DWM, Explorer, Steam, and SSH responsive when
  the task was stopped. The diagnostic probe then lost the guest seconds
  later. Hypervisor and kernel state were captured before reset. Exact
  `KiBugCheckData` is active 3, code `0x101` (`CLOCK_WATCHDOG_TIMEOUT`), with
  parameters `0x14, 0, 0xffffbf0a001f7580, 8`: processor 8 missed its clock
  watchdog. CPU 0 stopped in `KeAccumulateTicks -> KeBugCheck2 ->
  xHalHaltSystem`; every other active processor accepted the bugcheck freeze
  request and parked in `KiCheckStall`. CPU 5's sampled
  `AppleAgxWddm.sys+0x9a754` is the first prologue instruction of
  `ntasi_agx_uat_walk_cached` and is only where the freeze IPI interrupted it;
  it is not evidence of a driver lock or IRQL leak. The new WC path removed
  every KMD broadcast IPI, so this terminal failure is not the 0.1.818
  per-submit rendezvous trigger. The processor-8 clock/interrupt transport
  failure remains a separate system-stability blocker.
- The submit hot path also still creates excessive auxiliary work. The clean
  interval added 46,201 scheduler-DPC generations for 1,571 real submissions,
  4,644 completion drain passes of which 4,618 found no completion, and 4,577
  auxiliary-ring calls. Demand gating remains mandatory after the dominant
  declared-page publication cost is reduced.
- Preserved evidence: `build/gputriage/819-before.txt`,
  `build/gputriage/819-after.txt`, `build/gputriage/819-delta.txt`, and
  `build/gputriage/irqstall-20260823-083135/` including exact
  `KiBugCheckData`, all-CPU stacks/registers, timer-reflector snapshots, and
  EL2 interrupt state.
- Package SHA-256: KMD
  `5C887E56FA18273ABBC81C07AC4244E32B08DCCCCBCF8712472FD22D7DC9D3473`;
  INF
  `0C5DF70941382AB9211F62CF2004A2DE88CC6FC8D00E5CAAAB11AA78410DD46F`;
  CAT
  `65D9BA10479C118D5F3CDBBCEA5BF9D9E066DAC2C66B025EB20D6C52E4407AB1`;
  Honeykrisp
  `629AB6EF3215A3F0DA13D8DB934478C6ED282BF9EE9F97B782FB71FB27370407`;
  Triton
  `BB883962D6C9CBAD8AA548B8E69155AB325C908BF4616EA114E1D7FD3C2E2D30`;
  DXVK D3D11
  `0CB9B9CCF2E9CA51B8AA1297E0D65A1C3AC4870BB49711BEA64EE58A191E076F`;
  DXVK DXGI
  `F781C858A916D98833E753E25441CDCB401143C533709B2E455F51734C832342`.

## 0.1.820 -- WC-first allocations reduce cleaning but expose staging IPI

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v133/12840.
  The package was deployed live with the 0.1.819 GPU disabled, then the guest
  received a one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot. No no-GPU boot occurred. The boot
  selected sole-ranked `oem351.inf`, version `0.1.820.0`, and reached a
  responsive desktop with 197 exact GPU completions in the final baseline.
- Change: Windows Honeykrisp now exposes ordinary coherent/device-local memory
  as WC before the explicit `HOST_CACHED` WB type, matching Asahi's default
  GEM cache policy. Private executable and command-staging allocations also
  become WC; shared and externally visible executable allocations remain WB.
  Mesa source is `16c64076c9a5e72dd668d69ed46f0e5f823d2d80`.
- Verification before deployment: 9,695 normal and 9,695 ASan/UBSan checks,
  both scanout suites, ARM64/x64 D3DKMT ABI gates, strict ARM64 KMD build,
  packed-store, stack, link, package completeness, catalog coverage,
  signatures, and shipped-artifact verification passed.
- Cache-policy result: positive. In a live 24-submit compositor delta, direct
  WB classification fell to 26,389 pages, or 1,099.5 pages per submit, while
  WC classification advanced by 9,528 pages. Declared synchronization was
  0.974 ms/submit, including 0.709 ms of WB cleaning; final synchronization
  was 1.291 ms and total SubmitCommand CPU time was 2.975 ms. This short sample
  is not workload-matched to 0.1.819, so it is a functional direction check,
  not a final speedup claim.
- Publication result: negative and exact. The same 24 submits advanced local
  WC publication by 24 and broadcast publication by 24. WC command staging is
  gathered before KMD installs the submit-wide v5 flush run, so that early
  gather cannot see `HOST_WRITES_RELEASED` and invokes `KeIpiGenericCall`.
  The final complete v5 synchronization sees the proof and publishes locally.
  Stress was intentionally withheld because one all-core rendezvous per submit
  violates the stability gate. The next iteration must extend the already
  validated v5 producer-release proof to this exact early DMA-buffer gather;
  WC-first remains the default.
- Preserved evidence: `build/gputriage/820-before.txt`,
  `build/gputriage/820-idle2.txt`, and
  `build/gputriage/820-idle-delta.txt`.
- Package SHA-256: KMD
  `B8222E8B58FD0077890424A1CA9E21F6D51C010B446B8668A89D11A98395463B`;
  INF
  `B39ED16CCB2BD8957E509A0DD1AA220E49705F41D51659B2F379CF2E109E856E`;
  CAT
  `34F551EDA75950510F9859B328B936471EBFD8F725A0102BF7C1943AA8F0636B`;
  Honeykrisp
  `621B4365E6D68CC2FA297C253B6B1B6253DDE570F044329E2E19D60E69FD99A2`;
  Triton
  `35C1BD3DA893D42AD3340154B88B0E5B5E17F449BB647E5FEF761CC82366F411`;
  DXVK D3D11
  `E99CBCCEF4D99BA0F9FCCE9825FBE22FD6FB0CAA607EFA787D802FB7CAE7CE37`;
  DXVK DXGI
  `A43BFEDB8E36ED253B7493C0E1DEFAE34828D9D75244EF815F18BD753ABB1971`.

## 0.1.821 -- WC-first command staging uses local publication

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v133/12840.
  The signed package was installed live with the 0.1.820 GPU disabled, then a
  one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot selected sole-ranked `oem352.inf`,
  version `0.1.821.0`. No no-GPU boot or hot devnode restart occurred.
- Change: the early WC command-buffer gather now owns a purpose-specific direct
  flush run. It derives `HostWritesReleased` through the strict v5 predicate
  and applies the range with the original no-accounting policy. Legacy v1-v4,
  v5 without the proof, foreign, and malformed declarations retain the
  all-processor fallback. Non-submit synchronization is unchanged.
- Verification before deployment: the complete WDDM normal and ASan/UBSan
  suites passed, including 455 contract and 4,110 resolution checks. Strict
  ARM64 `/O2 /W4 /WX`, packed-store code generation, queue/TDR/linked-stack,
  package completeness, catalog coverage, signature, and shipped-artifact
  verification also passed.
- Publication result: positive and exact. The 85-second Steam plus 6,000-move
  cursor bracket recorded 1,523 real final synchronizations, 3,053 local WC
  publications, and zero broadcasts. The seven extra local publications came
  from non-final WC work; no all-core fallback ran. All 1,523 kicks completed.
- Performance result: positive but still inadequate. Across 1,530
  SubmitCommand calls, total CPU time averaged 3.122 ms. Final synchronization
  averaged 2.327 ms across 1,523 real submits. Declared synchronization was
  1.696 ms, including 1.202 ms of cache cleaning; it visited 1,980.5 and
  cleaned 1,952.5 unique 16-KiB pages per submit, or 30.5 MiB. Plan validation
  cost 0.435 ms, direct publication 0.169 ms, backing retention 0.508 ms,
  materialization 0.136 ms, and publication 0.119 ms. Relative to the similar
  0.1.819 Steam/cursor capture, total CPU time fell 20.3%, final sync 29.9%,
  declared sync 39.7%, cache-clean time 37.2%, and cleaned pages 44.3%.
- Correctness and stability result: positive for the bounded gate. The bracket
  produced 1,433 presents and 1,433 exact scanout completions. DCP A407/A408
  counts matched and D589 retired every transaction. Submit failures, TDR
  attempts, GPU faults, poison, outstanding/notifying fences, stale/conflicting
  bindings, kick failures, DCP overlap/token/drop errors, and System display
  reset events were all zero. DWM, Explorer, Steam, SSH, and the GPU devnode
  remained responsive after the capture.
- Preserved evidence: `build/gputriage/821-before.txt`,
  `build/gputriage/821-after.txt`, and `build/gputriage/821-delta.txt`.
- Package SHA-256: KMD
  `662085B23ECB519599DB0BD43929B24F152D906536688141779FAD3FE3FC154C`;
  INF
  `EEAB65ACC8E5FD45469FC51774F05AC542B54AE7D02DE1950A4CBC539BD71827`;
  CAT
  `AB21B935A3367ACC1FB4A6CDBDF5CE984CB47786DF1777D894F00EA4DB74E203`;
  Honeykrisp
  `4077DC016F220B4739040BD1C930AC2E199284412D00AA9B38AB342BA97D99BD`;
  Triton
  `FB96C04F99A459C2E189FA6D184A23285CDFA2D362F0C0FDC45CD30555F1DEB7`;
  DXVK D3D11
  `3DCCC1369A35EEB2FC2222C5E8AEFCFC45ED572653703C416A895DDE1866EB24`;
  DXVK DXGI
  `952023D7B2B9D97ED57913A3343417ED44B90A7B44397099EE06E06556796658`.

## 0.1.822 -- DeviceLock-epoch VA resolution cache

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v134/13016.
  The signed package was installed live with 0.1.821 disabled, followed by a
  one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot. No no-GPU boot or hot devnode restart
  occurred. The boot selected sole-ranked `oem353.inf`, version `0.1.822.0`.
- Change: replace the saturated physical shadow-owner cache with an 8,192-slot
  GPU-VA translation cache. Double hashing is bounded at 16 probes and a 70%
  insertion cap; exhaustion takes the exact path. The key includes UAT state
  identity, mapping generation, TTBAT, VM slot, and aligned 16-KiB VA. Entries
  retain only raw OK/unmapped walk results and lazily proven direct cache class.
  Allocation lifetime stays in the authoritative shadow registry. One shared
  upper UAT cache and VA cache feed retention, declared, plan, compute, and
  render consumers during one uninterrupted `DeviceLock` hold. Every lock drop
  ends the epoch and every consumer reapplies its own permissions.
- Verification before deployment: the full normal and ASan/UBSan host suites
  passed, including 457 contract and 11,501 cache behavior checks. Independent
  review found no release blocker. Strict ARM64 compile, packed-store, queue,
  TDR and linked-stack gates, package completeness, catalog coverage,
  signatures, and shipped-artifact verification passed.
- Correctness and stability result: positive for the bounded 89-second Steam
  plus 6,000-move gate. All 2,134 real kicks completed. The display produced
  2,099 presents and 2,099 exact scanout completions. Local WC publication
  advanced 4,272 times and broadcast remained zero. Submit failures, TDR
  attempts, GPU faults, poison, stale/conflicting bindings, kick failures,
  DCP overlap/token/drop errors, display resets, and outstanding/notifying
  fences were zero. DWM, Explorer, Steam, SSH, and the devnode were responsive
  after the capture.
- Cache result: correct but low-yield. Epoch starts and ends both advanced
  4,232; maximum probe length was 16 and occupancy stopped at the 5,734-entry
  cap. Translation hits were 821,993 against 11,660,238 misses (6.59%). Direct
  class hits were 69,206 across 8,468,854 requests (0.82%). All equations held:
  exact walks equaled misses plus bypasses and exact classifications equaled
  class misses plus bypasses. There were no stale epochs. The rejected old
  physical-owner counters no longer advanced.
- Performance result: positive but modest. Across 2,138 SubmitCommand calls,
  total CPU averaged 3.106 ms versus 3.122 ms in 0.1.821. Final sync averaged
  2.429 ms versus 2.327 ms, but this bracket visited 2,287.2 direct candidates
  per submit, 15.5% more than 0.1.821; normalized final cost fell from 1.175 to
  1.062 us/candidate. Present rate rose from 16.9 to 23.5/s, though the brackets
  are not frame-exact. Backing retention fell from 0.508 to 0.427 ms, plan
  validation from 0.435 to 0.406 ms, direct publication from 0.169 to 0.128 ms,
  and materialization from 0.136 to 0.099 ms. Declared synchronization was
  1.879 ms, including 1.122 ms cleaning 2,267 WB pages per submit.
- Root cause of the small win: a miss currently probes once during lookup and
  repeats the same chain during publication. The bracket paid 17,183,818
  lookup probes and 16,015,795 publication probes. The next iteration must
  return a stamped empty-slot token from lookup so exact-walk publication is
  O(1); retain 0.1.822 and build on it rather than restoring the useless owner
  cache.
- Preserved evidence: `build/gputriage/822-before.txt`,
  `build/gputriage/822-after.txt`, and `build/gputriage/822-delta.txt`.
- Package SHA-256: KMD
  `533DF5A2F135E912AEAF7BD662DAD14AC95B742EFFC9EA2F894936F2CC891482`;
  INF
  `5F004D1E804EC61D4C6AA15322A7FBEB96D3B5DEA9EE23CA51713DBA5FF0E411`;
  CAT
  `0342E28B5EE6DD74BC123824E111DE1CE70997B5A7B728E0CFB6A6EAB2CDFF03`;
  Honeykrisp
  `9F77CC36DCCEFD214890D57759BF5FE3F1C089CF7AC583E699A1BBABC6605B21`;
  Triton
  `43DF1F462AAC70B557D4067D5069A1991DFCF25512378046E3E85B3302AE8C9F`;
  DXVK D3D11
  `81FAD4B82D13E2D93DE722C988F86ED1047E8A029A0DA008D4D3C094CD2B75F6`;
  DXVK DXGI
  `97B017A5F3AACFB6EBE235677663A7F2BF0D0A38C24F06F9BF82120D5E289EE0`.

## 0.1.823 -- O(1) reserved-slot VA-cache publication

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v134/13016.
  The signed package was installed live with 0.1.822 disabled, followed by a
  one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot. No no-GPU boot or hot devnode restart
  occurred. The boot selected sole-ranked `oem352.inf`, version `0.1.823.0`,
  and the devnode reached `CM_PROB_NONE`.
- Change: a miss lookup now returns a DeviceLock-epoch-stamped VA and empty-slot
  reservation. After the authoritative UAT walk, publication validates the
  stamp, VA, slot bounds, load cap, and vacancy, then performs one slot store.
  Capped, exhausted, unavailable, or invalid reservations retain the exact
  fallback. Consumer permissions and the uninterrupted DeviceLock lifetime are
  unchanged.
- Verification before deployment: the full normal and ASan/UBSan suites passed
  with 11,509 cache behavior checks and 457 contract checks. Independent review
  approved the reservation lifetime. Strict ARM64, packed-store, queue, TDR,
  linked-stack, package completeness, catalog coverage, and signature gates
  passed.
- Live fast-path result: correct. The first boot record contained 1,076,218
  translation misses, 791,939 cache publishes, and 240,181 class publishes.
  Publication probes and publication-probe exhaustions were both exactly zero;
  lookup remained bounded at 16 probes. The record reported zero submit
  failures, TDR attempts, GPU faults, poison, kick failures, or broadcast WC
  publication.
- Stability result: negative for the bounded Steam plus 6,000-cursor-move gate.
  SSH disappeared before the post-probe. The held guest contained bugcheck
  `0x101 CLOCK_WATCHDOG_TIMEOUT`, Arg1 `0x14`, Arg4 `1`; CPU 1 stopped receiving
  clock interrupts while the other CPUs entered `KiCheckStall`. This is the
  same platform timer-reflector class previously captured on CPU 8, not a GPU
  submit/TDR/fault result. No post-bracket performance delta is claimed.
- Preserved evidence: `build/gputriage/823/initial.txt`,
  `build/gputriage/823-before.txt`, and `build/gputriage/823-hang/`.
- Package SHA-256: KMD
  `6AAFBDA4AE7829C48C882B4A50BAE0A7465D9A761CD13AE4FDA0605F1C3F2DCA`;
  INF
  `C94D26D7372A2C1117FABA80B3B50D03259257D6E3FE823B3357C4CD5E727A07`;
  CAT
  `1186F1E1AB5E0CDB7ABAF5AD989A1DC3B214DF8FA97AD5AFBD3C84A9BC421E7D`.

## 0.1.824 -- DXVK retains Honeykrisp WC-first upload memory

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v134/13016.
  The signed package was installed live with 0.1.823 disabled, followed by a
  one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot. No no-GPU boot or hot devnode restart
  occurred. The boot selected sole-ranked `oem354.inf`, version `0.1.824.0`,
  and the devnode reached `CM_PROB_NONE`.
- Change: pinned DXVK no longer sets `preferCachedMemory` for Honeykrisp merely
  because Honeykrisp is a tiler. The allocator therefore stops rewriting
  ordinary coherent upload-pool masks to require `HOST_CACHED`, retaining
  Honeykrisp's Asahi-compatible WC-first memory order. Explicit
  `HOST_CACHED`/readback allocations, render-pass tiler behavior, and all
  non-Honeykrisp devices are unchanged. The exact upstream-source patch is
  retained as `gpu/dxvk-port/patches/0012-honeykrisp-write-combined-uploads.patch`.
- Verification before deployment: the official pinned DXVK ARM64 build,
  imports/exports/PE gates, complete Aurora UMD rebuild, full normal and
  ASan/UBSan driver suites, strict ARM64/package/catalog/signature gates all
  passed.
- Performance result: positive. A matched Steam interval completed 456
  SubmitCommand calls, 450 final synchronizations, and 430 exact presents.
  Total submit CPU was 2.518 ms/call, down 18.9% from 0.1.822's 3.106 ms.
  WB cleaning fell from 2,267 pages and 1.122 ms per submit to 15.24 pages and
  0.0110 ms, reductions of 99.3% and 99.0%. The interval classified 1,553.9 WC
  pages per submit and used zero broadcast WC publication.
- Stability result: positive for the former failure trigger. With Steam open,
  interactive tasks moved the hardware cursor 6,001 times and produced 2,259
  additional submits plus 2,197 exact presents/scanout completions. DWM,
  Explorer, Steam, SSH, and the devnode remained live. There were zero submit
  failures, TDR attempts, GPU faults, poison sites, kick failures, display
  completion mismatches, or compositor faults. The first task reached its
  40-second harness limit after 3,001 moves; a second 3,000-move task completed,
  making the combined count exact without exceeding the two-minute gate.
- Remaining measured cost: the cursor interval visited 4,270 direct pages per
  submit and spent 2.400 ms in final synchronization while cleaning only 7.24
  WB pages. It also generated 20.24 scheduler-DPC generations and 2.95 empty
  completion drains per submit. Repeated WC census/classification is the next
  submit target; false interrupt/work admission remains the next idle target.
- Preserved evidence: `build/gputriage/824/before.txt`,
  `build/gputriage/824/steam-after.txt`, `build/gputriage/824/steam-delta.txt`,
  `build/gputriage/824/cursor-after.txt`,
  `build/gputriage/824/cursor-delta.txt`, and health/status records beside
  them.
- Package SHA-256: KMD
  `04E91EAB6640C6BD88F265C11DDE0B32BD3FF722914EC9C1589DF0C2A1250759`;
  INF
  `66008BC5F7BE142EA1D78950871D51BBA077FDA281DAC34743960C74667D1EC7`;
  CAT
  `E0BA3449FE6CA02518F5EC0FCEF4FF1306E12DE72C064E3C6152EB3EAB0DD070`;
  Triton
  `54C52BD22B50AC704CF0D55DEF2EA75C9F85296D3E8A57B710BE2B3B060A3EF7`;
  DXVK D3D11
  `9FB1BB10897F046ED34E560C86FF2AA83B2D0F4699B4465B12AE5C2F24F0285A`;
  DXVK DXGI
  `238479C7FEE0B1DE4B343016E7C40551CC9F99CA67FC4416FC0328BB9CCB5487`;
  Honeykrisp
  `380CFE5D09F707E13F8C2C1894ADBDD0DF1BB5B2C2D47D1DC37C7E559843E5B5`.

## 0.1.825 -- exact-vector persistent WC certificate

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v135/13112.
  The signed package was installed live with 0.1.824 disabled, followed by a
  one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot. No no-GPU boot or hot devnode restart
  occurred. The boot selected sole-ranked `oem352.inf`, version `0.1.825.0`,
  and the devnode reached `CM_PROB_NONE`.
- Change: retain up to eight exact v5 clean-range vectors per user UAT. A hit
  reuses the previously proven WC census while still executing the required
  local ordered publication. The key includes exact byte ranges, VM/UAT,
  process, per-process binding, and global opposite-cache-class conflict
  epochs. WB, mixed, shadow, unmapped, overflow, and stale cases remain exact.
- Verification before deployment: the full normal and ASan/UBSan host suites,
  strict ARM64 compile, packed-store, queue/TDR stack, linked-stack, package,
  catalog, signature, and shipped-artifact gates passed. Independent review
  found no correctness blocker. The v135 probe was corrected to print all 12
  certificate counters copied by KMD.
- Performance result: negative. In a steady 20-second Steam interval, all 343
  lookups missed, all 343 misses were exact-vector range misses, and zero
  certificate hits or hit pages occurred. Every sample reported a logical
  read-set change; the average clean vector contained 8.42 ranges. The
  eight-way cache therefore cannot reuse a whole vector when one or more
  per-submit command ranges change. It republished a safe certificate 343
  times and rejected one ineligible range per submit without weakening the
  exact fallback. This iteration must be replaced by per-range certification,
  not a larger whole-vector cache.
- Measured cost in that interval: 343 SubmitCommand calls averaged 4.265 ms;
  final synchronization averaged 3.346 ms while classifying 4,368.1 direct
  pages per submit. Declared synchronization averaged 2.780 ms, backing
  retention 0.565 ms, materialization 0.125 ms, and publication 0.177 ms.
  Only one WB page was cleaned per submit; local publication advanced twice
  per submit and broadcast publication remained zero. The bracket is heavier
  than the matched 0.1.824 reference, so it is evidence of zero certificate
  yield, not a frame-matched regression claim.
- Correctness result before the platform stop: all 343 kicks completed and all
  343 presents received exact scanout completions. Submit failures, TDR
  attempts, GPU faults, poison, kick failures, display mismatches, and
  broadcast WC publication were zero.
- Stability result: negative for the loaded-Steam 6,000-move cursor gate. The
  system ended in bugcheck `0x1DB IPI_WATCHDOG_TIMEOUT`, not a GPU TDR. CPU 1
  entered `KeBugCheck2`; every peer froze in `KiCheckStall` through
  `KiIpiProcessRequests`. This matches the separately root-caused Fast-IPI
  transport priority inversion: an older active Windows token can suppress a
  newer deliverable request until the exact 300 ms watchdog expires. Preserve
  the certificate result separately; fix transport wake acknowledgement before
  using cursor load as a performance gate again.
- Preserved evidence: `build/gputriage/825/steam-delta.txt`,
  `build/gputriage/825/cert-before.txt`,
  `build/gputriage/825/cert-after.txt`,
  `build/gputriage/825/cert-delta.txt`, and
  `build/gputriage/825/cursor-hang/`.
- Package SHA-256: KMD
  `0A51E218254438905862008E237D344C14BB457AFFCBD8FCBB2ED621D528078C`;
  INF
  `410B50E092F4601693560B116D5440E4A888D9B13B46739614CBE11EF0E2C82D`;
  CAT
  `22D967F614D532B822924E0DB6E58D41AE7957E5E5108BA8428579650EB45F1F`;
  Honeykrisp
  `C114D95E77CEF1D996F73D0026A4E40AECC79DDD513C7B53E06A843368026352`;
  Triton
  `25269AF5057774CECC5E8B781308BB5E2804F7C912CB77D9E6B34CB24C51B63A`;
  DXVK D3D11
  `5982E3D30C8978CC2BD554D9E2141999591007A8AC64BD8E8A20C211B865BE5C`;
  DXVK DXGI
  `8A982F6E7233D45E148107EB82F07476EA6D02D144276FFF1F5257C921627612`.

## 0.1.826 -- Fast-IPI transport wake retires at acceptance

- Date: 2026-08-23.
- Correction: the originally reported 71.6-second result did not exercise c245.
  DriverStore selected `oem354.inf`, but the early HAL loader used the older
  accepted System32 image. Its loaded `.text` was 52,440 bytes with SHA-256
  `E988BB870FFC6D68A8511EF3EFA9AECEC7A229A191FB17CB0CFC1BF7B15AE386`.
  The apparent positive c245 result is invalid.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v135/13112.
  The AIC HAL package and versioned GPU package were installed live, followed
  by a one-shot shutdown, physical reset, and cold GPU-enabled
  `internal-storage --gpu-initdata` boot. No no-GPU boot or hot devnode restart
  occurred. The boot selected sole-ranked AIC `oem354.inf`, version `1.0.0.7`
  dated 2026-08-23, and GPU `oem80.inf`, version `0.1.826.0`. The GPU reached
  `CM_PROB_NONE` at native 120 Hz.
- Root cause: the m1n1 Fast-IPI transport is one-deep. The HAL retained its
  transport generation until Windows controller EOI, so an older active token
  could suppress a newer deliverable IPI. A 250 ms retry replayed only the old
  token, leaving less than 50 ms before Windows' exact 300 ms IPI watchdog.
  The scheduler-lock stack was the victim, not the cause.
- Change: after publishing the exact Windows active token and a memory barrier,
  Accept commits the m1n1 transport wake before returning the line. The exact
  Windows token remains active until its matching EOI. Replays are idempotent;
  a failed commit restores any popped IPI/local request and fails closed. This
  matches Asahi's ordering, which acknowledges the physical Fast-IPI latch
  before running its software IPI mux.
- Verification before deployment: AppleAic strict normal and ASan/UBSan host
  suites passed, 33/33 HAL hardware contract tests passed against the built
  artifact, and default, diagnostics, and QEMU-doorbell ARM64 variants passed.
  The installed HAL DLL SHA-256 matched the locally built candidate exactly.
- Exact c245 hardware result: negative. Package `1.0.0.8` used the proven
  leaf-only HAL signature envelope, Windows validated both the DLL and catalog,
  and the cold boot loaded c245 `.text`: 52,600 bytes with SHA-256
  `099F15885531C5F65628A6548DB4CC5F799511D77CF473AD0945975FA98EC76F`.
  During driver loading Windows stalled in a cache-sweep IPI rendezvous before
  SSH became reachable. CPU 8 waited in `KiIpiWaitForRequestBarrier` under
  `KiSweepDcacheBySetWay`; CPU 9 originated `KeIpiGenericCall` from
  `MiTransformValidPteViaIpi`.
- Exact failure boundary: m1n1 had no outstanding transport state on any live
  CPU, every emitted generation had a matching commit, and all 32 HAL
  transport-control words were zero. The remaining bug is above the physical
  wake: the HAL admitted multiple simultaneously active tokens for the same
  Windows class-0 IPI while retaining another class-0 pending bit. CPU 0 held
  raw tokens `0x70040001` and `0x71040001` with `PendingIpiMask == 1`; CPU 1
  held `0x6c040001` and `0x6d040001` plus a hardware token with the same pending
  bit. Accept-time transport retirement is required, but a new generation must
  not republish an equal-class Windows line before the prior token's controller
  EOI. Different-class nesting remains required.
- Original GPU correctness observation, collected with the old HAL: the first
  measured 30-second stress interval completed 334 hardware kicks, 301
  presents, and 300 exact scanout
  completions. The final record contained 2,115 completed kicks and 2,069
  presents/exact completions. TDR attempts, GPU faults, poison, kick timeout or
  failure, display mismatch, and outstanding fences were zero.
- Original GPU performance observation, collected with the old HAL: this
  version intentionally changes interrupt transport, not submit memory work.
  The 30-second stress interval averaged
  2.556 ms per SubmitCommand and 1.749 ms per final synchronization while
  visiting 3,594.0 direct pages per real submit. The whole-vector WC
  certificate remained low-yield: four hits and 1,028 hit pages against 334
  lookups. Per-range certification remains the next memory iteration.
- Preserved evidence: `build/gputriage/826/initial.txt`,
  `build/gputriage/826/stress-before.txt`,
  `build/gputriage/826/stress-after.txt`,
  `build/gputriage/826/stress-delta.txt`,
  `build/gputriage/826/final.txt`,
  `build/gputriage/826/final-health.txt`, and
  `build/gputriage/826/cursor-log.txt`.
- Rejected `1.0.0.7` package SHA-256: AIC HAL DLL
  `D2C84552AF43CEDA2C2021CAD99B605F9F5AF8CD5B0C1F573CD0F6AA8F87668B`;
  AIC HAL INF
  `FA465BB0BD10A1B58CB6548D84E65766C98A4871F6F7F70BC41AAE2C32A7A469`;
  AIC HAL CAT
  `8808E13261DD8B2847B45C50F63A936E8C8AEFC496EF10C9F7D9E2F170DCC051`;
  GPU KMD
  `0A526B661B248A4197634E059EDED08CF4992665667231AF21BA9B935CD9CF2F`;
  GPU INF
  `1BA0917D4CA258C01F2DA115708F64B2B3D4BCE280B74B821595CB11B7791845`;
  GPU CAT
  `3C8BFBB6EDB2ECBA7A18F9A32280104652D41296C15BFB6E1D5564349BC996CC`.
- Exact loaded `1.0.0.8` package SHA-256: AIC HAL DLL
  `C3EA5E98E611289831BD0B8D59EDCB7510DFACC1E3EDADB94C33BE95DA70ED05`;
  AIC HAL INF
  `A8ECE6FBE735501FF28C089DA0FFECDD24F1B26585818174B4E1A9E5EC019FD6`;
  AIC HAL CAT
  `79031008A7E5C28C9893DD96A4760C1ED03AA949668B09FFA44E26CAF05823E1`.

## 0.1.827 -- per-page WC topology certificate works; C8 blocks the gate

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v135/13112.
  The signed package was installed live, followed by one bounded shutdown,
  physical reset, and a cold GPU-enabled `internal-storage --gpu-initdata`
  boot. No no-GPU boot or hot devnode restart occurred. The boot selected the
  sole-ranked `oem352.inf`, version `0.1.827.0`; the GPU reached
  `CM_PROB_NONE`, DWM and Explorer started, and Windows reported 120 Hz.
- Change: replace the exact-vector WC certificate with a 32,768-entry,
  four-way cache keyed by native 16-KiB GPU VA. Its authority key covers the
  exact UAT identity and page-table generation, VM ID, process identity and
  lifetime, per-process binding generation, and global opposite-cache-class
  conflict generation. A replay proves every page in a range before changing
  submit accounting, then feeds every physical page through the existing
  submit-wide dedup table. Any miss, collision, stale VA-to-PA identity,
  remap, ownership change, or mixed/WB/shadow page retains the exact walk.
  Hits retain the v5 host-release requirement and local WC publication
  barrier; legacy or foreign work remains conservative.
- Verification before deployment: strict ARM64 compile/link, packed-store,
  queue/TDR/linked-stack, package completeness, catalog coverage, signature,
  and shipped-artifact gates passed. The normal and ASan/UBSan direct-binding
  suites passed 103/103 checks. Independent peer review found no corruption
  or hang blocker and approved the fail-closed authority and replay ordering.
- Performance result before the platform stop: positive and material, but
  cumulative rather than a completed interval. Across 235 real submits, the
  cache replayed 195,415 pages, produced 171 submit hits, and recorded zero
  publish failures or broadcast WC publication. This is 63.45% of all 307,983
  direct candidates and 72.77% of lookups despite 60 topology invalidations
  during boot and Steam startup. Total SubmitCommand CPU averaged 1.875 ms,
  final synchronization 0.849 ms, declared synchronization 0.268 ms, and
  direct publication 0.125 ms. The preceding 0.1.826 loaded interval averaged
  2.556 ms total and 1.749 ms final synchronization, so the direction and
  magnitude are decisive; a stable bracket is still required before claiming
  a matched percentage.
- GPU/display correctness before the stop: all 235 kicks completed, 228 of
  228 presents received exact scanout completions, and the final fence census
  was empty. Submit failures, TDR attempts, GPU faults, poison, kick failures,
  display mismatches, and broadcast WC publication were zero.
- Stability result: negative. During the bounded Steam plus hardware-cursor
  gate, SSH disappeared before the post-capture. Exact held-state
  `KiBugCheckData` was `0xC8, 0, 0, 0, 0` (`IRQL_UNEXPECTED_VALUE`), not a GPU
  TDR. CPU 2 entered `KeBugCheck2 -> xHalHaltSystem` from
  `KeClockInterruptNotify` while running the memory combiner; every peer
  accepted the freeze IPI and parked in `KiCheckStall`. The last valid GPU
  record was already fully drained. This reproduces the independent
  interrupt-return/IRQL class seen in 0.1.816--0.1.818 and does not identify a
  WC-certificate corruption path. Keep the optimization, fix the platform
  interrupt/IRQL failure, and rerun the stable delta.
- Preserved evidence: `build/gputriage/827/before.txt` and
  `build/gputriage/827/hang/`, including exact bugcheck data, all-CPU stacks,
  and decoded EL2 timer-reflector state.
- Package SHA-256: KMD
  `0C448A54E2CC758C75C6FDCF483D33AC550998942C89A6A291E0E8C8A7AFAFC6`;
  INF
  `51338CCCA863F812F7288684474389DC739E48BB25A621A246867A2518053F13`;
  CAT
  `1BD758F147DBB57658B02576EED8B7D8C9868D69BFDE2E55D476924DAFE0D023`.

## 0.1.828 -- exact UAT table aliases remove repeated ledger scans

- Date: 2026-08-23.
- Target: J414s, native fixed 120 Hz, diagnostics level 2, ABI v135/13112.
  The signed package was installed live, followed by a one-shot shutdown,
  physical reset, and cold GPU-enabled `internal-storage --gpu-initdata` boot.
  No no-GPU boot or hot devnode restart occurred. The boot selected sole-ranked
  `oem80.inf`, version `0.1.828.0`; the GPU reached `CM_PROB_NONE`, and DWM,
  Explorer, native fixed 120 Hz, and Steam loaded.
- Change: add a 256-entry caller-owned physical-table alias array beside the
  existing upper-walk cache. A hit identifies the tracked UAT table in O(1)
  and revalidates its live ledger entry, exact 16-KiB physical base, CPU
  cookie, and mapped span. Collision, stale entry, teardown, or mismatch
  falls back to the former exact scan through at most 256 tables. The mapper
  ABI and all leaf authority remain unchanged. The retained 0.1.827 per-page
  WC topology certificate continues to fail closed.
- Verification before deployment: kernel-UAT, direct-binding, submit
  resolution, normal, ASan/UBSan, strict ARM64 `/O2 /W4 /WX`, linked-stack,
  packed-store, package, catalog, signature, and shipped-artifact gates passed.
  Independent review approved the exact validation and fallback rules. A host
  microbenchmark reduced one million repeated resolutions of the last of 128
  live tables from about 78.6 ms to about 1.9--2.0 ms.
- Hardware performance result: positive. The controlled 20-second Steam
  bracket completed 256 SubmitCommand calls and 251 real submissions. Total
  submit CPU averaged 1.708 ms/call; final synchronization 0.828 ms/submit;
  declared synchronization 0.157 ms; plan validation 0.626 ms; backing
  retention 0.569 ms; materialization 0.175 ms; and publication 0.115 ms.
  It classified 557,634 direct pages, or 2,221.6 per real submit. The WC
  certificate replayed 523,256 pages (93.84%) and read-retention hit 239/251
  lookups. This is not a matched percentage against 0.1.827 because this
  bracket carried 69.5% more pages per submit; despite that heavier workload,
  total, declared, and backing times were all lower.
- Hardware correctness result: all 251 kicks completed and all 228 presents
  received exact scanout completions. Submit failures, TDR attempts, GPU
  faults, firmware-down, poison, kick timeout/failure, display mismatch,
  outstanding fences, broadcast WC publication, and certificate publication
  failure were zero. The later cumulative capture remained clean through 557
  completed kicks and 516 exact presents.
- Remaining measured cost: the plan walk dominates final synchronization at
  0.626 ms/submit. Materialization cleared 1,240,720,768 bytes of VM structure
  storage (4.71 MiB/submit), and scheduler admission generated 5,648 DPC epochs
  (22.5/submit). These are the next isolated submit-memory and idle targets.
  The independent exact `0xC8 IRQL_UNEXPECTED_VALUE` platform investigation
  remains open and is not attributed to unfinished GPU work.
- Preserved evidence: `build/gputriage/828/before.txt`,
  `build/gputriage/828/after.txt`, and `build/gputriage/828/delta.txt`.
- Package SHA-256: KMD
  `0D97B49CA528AD48B21670ED03F3E5CB6111CEDC87198DB0EBB1488E519969F4`;
  INF
  `50562A77EAFDF8F2A4C8E4708A65912555B10ABB01648813C8C8B769D7FA2A3C`;
  CAT
  `3D620B13C252D82623D037E394596FC99E61B0341CF0929C37BC53C1B7EA3519`.

## 0.1.829 -- complete v5 clean set removes the redundant derived-page walk

- Date: 2026-08-23.
- Change: after the complete v5 clean vector succeeds with no unmapped page,
  arm a stack-only proof keyed by the exact submit packet, VM identity, mapping
  generation, TTBR physical address, and VM ID. Plan attachments and executable
  ranges wholly covered by that vector use bounded containment validation
  instead of repeating UAT permission, direct-binding, shadow-copy, and
  publication work. Any stale epoch, incomplete producer release, unmapped
  page, range gap, legacy packet, malformed range, or identity mismatch takes
  the unchanged exact page path.
- Verification before deployment: normal and ASan/UBSan host suites, strict
  ARM64 `/W4 /WX`, packed-store, queue/TDR, and linked-stack gates passed. The
  maximum linked stack chain remained `0x1c80`. The signed package was installed
  live as the sole `0.1.829.0` GPU package with ConfigFlags zero, followed by a
  one-shot shutdown and cold GPU-enabled boot.
- Hardware result: blocked before a valid GPU performance bracket. The exact
  c245 HAL loaded, but Windows stalled during driver loading in a cache-sweep
  IPI rendezvous before SSH or the desktop became reachable. Held-state proof
  identified duplicate same-class Windows IPI admission above an otherwise
  fully committed physical Fast-IPI transport. This is a platform interrupt
  failure; no GPU fault, TDR, or correctness failure was observed, but no
  0.1.829 submit timing is claimed. Keep the fail-closed optimization and rerun
  the same package after the isolated HAL admission fix.
- Expected performance effect: the 0.1.828 profile spent 0.626 ms/submit in the
  repeated plan walk. Covered v5 derived ranges should remove most of that
  work, but this remains an estimate until the blocked hardware gate is rerun.
- Package SHA-256: KMD
  `9881716BAD6F83047DAC894AAD110011E3B3323939E002E871E27FB449AF02D6`;
  INF
  `4FC1FEAAF4B26A714B9C58D2C8C617DB661798619D4D768F3DFEDBC16BEB1F60`;
  CAT
  `04666AFF808607836C43EA482A234C986B1993ECEAE2B84F200119291D4B5C09`.

## 0.1.830 -- O(1) read-set range certification above the per-page WC replay

- Date: 2026-08-23.
- Motivation: live v135 diagnostics on the 0.1.829 package measured declared
  read-set synchronization as the largest single submit component at about
  1.07 ms/submit (SUBMIT_PERF_READ ticks=15,420,592 over 602 calls), walking
  1,846 pages per submit to find only 330 shadow pages in the whole capture.
  Even a full per-page WC replay still pays three hash probes per 16-KiB page
  per submit; the read set itself is stable across submits.
- Change: add a persistent per-UAT read-set RANGE certificate above the
  0.1.827 per-page WC certificate. After the exact census proves a declared
  v5 clean range entirely WC-direct (zero shadow, unmapped, and writeback
  pages, no staged maintenance), the range's exact (gpu_va, length) and its
  census page count are retained in a 1,024-entry four-way table. A warm
  submit replays a certified range in O(1): no per-page UAT walk, shadow
  lookup, classification, or dedup feed. Authority is the exact WC binding
  key (VM identity, mapping generation, process identity and generation,
  binding mutation generation, opposite-cache-class conflict generation, VM
  ID) PLUS the adapter-wide allocation-shadow publish generation, so a page
  that becomes a shadow owner retires every certified range even without a
  local PTE write; on that specific miss reason the per-page WC replay also
  sits out one submit so the exact census re-proves and re-publishes every
  range under the new shadow generation. Hits still execute the single local
  WC publication barrier. Any miss, stale entry, integrity disagreement, or
  key mismatch takes the unchanged exact per-page walk; no certificate
  failure can fail a submission.
- Diagnostics: contract v136 appends the read_range_certificate_* census
  (lookups, hits, hit_pages, misses, publishes, publish_failures,
  invalidations, shadow_epoch_misses, submit_hits, full_submit_hits,
  stale_drops, occupancy_high_water); the probe prints it as
  READ_RANGE_CERT. hit_pages against SUBMIT_PERF_READ pages is the fraction
  of the census replayed in O(1); full_hits counts submits whose declared
  walk was skipped entirely.
- Verification before deployment: normal and ASan/UBSan host suites passed
  (direct-binding 184 checks including the new range-certificate authority
  and cache suites; contract layout pins v136 at 13,208 bytes), strict ARM64
  `/O2 /W4 /WX` compile/link, kernel-safety (79 sources), packed-store,
  queue/TDR stack, and linked-stack gates passed; the maximum linked chain
  remained `0x1c80`. The diagnostics (AGX_GPU_DIAG=2) package was built and
  embed-signed; the guest was unreachable, so the MakeCat catalog step is
  pending the next guest boot (rerun the package build or
  tools/gputriage/make-catalog-on-guest.sh against the same stage).
- Hardware result: rejected after a cold GPU-enabled boot. The exact v136
  record captured 1,116 completed submissions before GPU progress stopped for
  about 1.48 seconds. Windows invoked TDR once; retained ASC restart failed at
  stage 21 with `0xc0000483`, then paging, completion, and mailbox poison
  latched, `FIRMWARE_DOWN` reached five, DWM restarted once in `udwm.dll` with
  `0xc00001ad`, and four later D3DKMT calls returned device-removed
  `0x88760870`. Submit admission itself remained clean: 1,144 SubmitCommand
  entries, zero submit failures, 1,116 kicks with zero kick timeout/failure,
  and 1,116 completion notifications before the terminal fence.
- Performance result before the failure: the certificate did remove the
  intended walk cost. It hit 5,825 of 13,608 ranges and replayed 1,262,882 of
  1,642,860 pages in O(1), with zero stale drops, publish failures, or shadow
  epoch misses. Declared read synchronization fell from about 1.07 ms/submit
  to 0.183 ms/submit. The speedup is real, but the implementation is not safe
  enough to ship until the missing authority/lifetime condition is found and
  fixed.
- Platform discriminator: all ten CPUs were idle when captured, and the
  current boot log contains no EL2 `IPI-STALL` report. This is a GPU execution
  failure, not the independent reciprocal Fast-IPI deadlock.
- Packaging defect: this was not a one-variable package. It also replaced the
  working 0.1.829 patched DXVK pair (`9E50D527...` / `2ED684E5...`) with
  functionally different binaries (`2869F4EF...` / `84F22E96...`). Removing
  Authenticode and hashing `.text` and `.rdata` confirms real code changes;
  Triton and Honeykrisp are code-identical. The next iteration must preserve
  the exact working 0.1.829 user-mode bytes while fixing the KMD certificate,
  so hardware tests isolate one change.
- Preserved evidence:
  `build/gputriage/logs-20260823-205423-readset830-poison-live/` and the exact
  v136 paging-diagnostics capture taken at 20:54 local time.
- Package SHA-256: KMD
  `598883D569B30D34D17EB9047D4497B73783DBDC862C531ED2DD423042DD2314`;
  INF
  `30C65BEC4FD1F154D0E271313D8AA1B3BE51F11646E27AE04D4D4F808A882F2C`.

## 0.1.831 -- exact render-stack A/B and hardware-walk certificate identity

- Date: 2026-08-23.
- Purpose: isolate the rejected 0.1.830 KMD optimization from its unintended
  user-mode code change. The package now accepts an explicit pre-signed render
  stack only with caller-supplied SHA-256 values for all five members. A
  KMD-only iteration copies those bytes without signing them again; a missing
  file or one-bit hash mismatch stops packaging before the driver build.
- Exact user-mode baseline: the staged package is byte-identical to the
  working 0.1.829 render stack: Triton
  `9B2C07C638C68D2DDA52FD7F562142921A5405C3D97881E651CCA7D5B425535E`,
  D3D11 DXVK
  `9E50D527D6F2EDD570B528933AF593068D8DF584E2B46741A4153F14564C6AE2`,
  DXGI
  `2ED684E5DA0DF44AF1275A80DD0D32DEE05831B77691FE8C766CBF905863AB7C`,
  Honeykrisp
  `65BFF6CE0007FC4D76736029043F915C7DCF9882399668C35CC7D7A4D5C41D04`,
  and ICD JSON
  `E3D4E25B14F15C85B4A9E8405FADF6858F8CA2AA5607B1D3214D58C0E2A73E4F`.
- Certificate hardening: the read-range authority now records the exact TTBAT
  physical address and process-root physical address used by the hardware
  translation. Either identity changing retires the table before replay. This
  is fail-closed hardening, not a claimed explanation for the 0.1.830 TDR:
  current root migration replaces and frees the `UserUatState` that owns the
  table, while in-place PTE and binding changes already move their generations.
  The audit found no reachable stale-root survivor and no uncovered shadow,
  UAT-mutation, binding-lifetime, cache-class-conflict, concurrency, overflow,
  or fallback path under the held `DeviceLock`.
- Host verification: normal and ASan/UBSan suites pass. Direct-binding tests
  now pass 187 checks, including exact TTBAT and process-root retirement. The
  strict ARM64 `/O2 /W4 /WX` build, packed-store, queue/TDR stack, and linked
  kernel-stack gates pass; the maximum linked chain remains `0x1c80`.
  Artifact-content checks pass, all package binaries are ARM64, and a
  deliberately wrong render hash is rejected before build. The catalog was
  generated and signed on the Windows target, then the sealed package and
  artifact verifiers both passed. The staged and installed KMD is
  `D9AD782A24F7653E8ACEC1B1180E07AD961951636B922010E059B9CF98EEBD0F`
  and INF is
  `E331C9D73763548948D41341BEA45617F23F8AAF3D4EEC251933252C3F444BF0`;
  the signed catalog is
  `55F145C5E47C81F93F53FB86D544432153AB2DA9F13F35F318350D175ED71A1A`.
- Hardware result: accepted as a stable, fail-closed correction, but not as a
  sufficient performance result. The live deployment installed as
  `oem352.inf`; Windows reported `Apple M2 Pro GPU`, version `0.1.831.0`, and a
  running KMD whose SHA-256 exactly matched the staged artifact. The cold-boot
  gate reached 189 GPU submits and 190 successful completion notifications
  with zero submit failures, kick timeouts/failures/not-ready results,
  firmware-down events, poison, completion poison, or TDR recovery attempts.
  All 132 scanout presents completed exactly and the fixed 120 Hz IOMFB mode
  remained active. The boot log contained no `IPI-STALL` observation.
- Performance result: the safe certificate still leaves substantial work.
  Over the captured 189 calls, submit CPU cost was 2.882 ms/submit; read sync
  was 0.815 ms/submit, backing retention was 0.816 ms/submit, final sync was
  1.506 ms/submit, materialization was 0.221 ms/submit, and publication was
  0.106 ms/submit. `READ_RANGE_CERT` hit 551 of 2,726 range lookups (20.21%)
  and covered 1,969 pages, while the submit read-retention cache hit 123 of 189
  lookups (65.08%). The build removes the 0.1.830 package confound and closes
  the root-identity hole, but the restored exact user-mode stack and added root
  identity checks cannot be separated causally by this combined correction.
  The remaining measured sync and retention cost stays open for the next
  one-variable iterations.

## 0.1.835 -- native AGBP local segment exposes a 16 KiB paging shape

- Date: 2026-08-24.
- Change: split the authenticated 1 GiB AGBP extent into physically disjoint
  KMD cached, 256 MiB VidMm local, and KMD/DCP noncached regions. Advertise the
  local region as a CPU-visible, 64-KiB-placement WDDM segment and prefer it
  only for ordinary private WC Honeykrisp allocations. Aperture residency,
  sparse allocation shadows, display, sharing, imported memory, and page
  tables remain available as the fallback/correctness path.
- Pre-deployment verification: normal and ASan/UBSan host suites passed; the
  strict ARM64 `/O2 /W4 /WX` driver built and linked; package verification
  pinned the exact accepted 0.1.834 user-mode stack.
- Hardware result: rejected on the first cold boot with
  `VIDEO_MEMORY_MANAGEMENT_INTERNAL` `0x10E`, subtype `0xB`. No LogonUI frame
  appeared. This was a GPU/VidMm failure, not the independent IPI stall.
- Halted-guest proof: bugcheck Arg2 is an exact
  `DXGKARG_BUILDPAGINGBUFFER` whose operation is 11
  (`UPDATE_PAGE_TABLE`). The request is CPU-virtual level 0, flags zero,
  `hAllocation=NULL`, StartIndex zero, four PTEs, and FirstPteVA `0x02000000`.
  Its four valid Segment0/NX PTEs name consecutive PFNs
  `0x1035a9d4..0x1035a9d7`, exactly one 16-KiB-aligned native AGX leaf.
- Driver proof: the crash-resilient adapter record at offset `0x47dc0` contains
  internal `STATUS_INVALID_HANDLE`, operation 11, detail 17 (`LEAF_4K`). The
  old paging-DMA classifier accepts only its previously measured 16-entry
  64-KiB handleless shape, so `AgxwPrepareLeafEntries` rejected this new
  four-entry shape despite it being directly representable. The generic
  failure boundary converted that internal error to
  `STATUS_GRAPHICS_ALLOCATION_BUSY`.
- VidMm contract proof: exact target `dxgmms2.sys` 26100.9168 accepts success
  or genuine `STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER` from this completion
  path. Any other failure reaches bugcheck `0x10E/0xB`; an allocationless
  update has no allocation fence on which VidMm could wait. The correction is
  therefore to extend the existing process-owned paging-twin proof to this
  exact one-native-leaf shape, not to return a different status, disable the
  local segment, or admit arbitrary handleless memory.

## 0.1.839 -- four-PTE paging-twin correction still rejected by VidMm

- Date: 2026-08-24.
- Change: retain the 256 MiB native AGBP VidMm segment and extend the
  process-owned paging-DMA twin classifier from the established sixteen-PTE
  form to the four-PTE/native-leaf form observed in 0.1.835. The portable
  validator checks the complete request geometry, source PTEs, and substituted
  twin encoding before any page-table state is published.
- Pre-deployment verification: the normal and ASan/UBSan host matrices passed,
  including the portable paging validator and backing-pool parity tests. The
  strict ARM64 `/O2 /W4 /WX` build, package sealing, and artifact checks passed.
  The signed KMD SHA-256 was
  `E390055D16822A2B39AA4D1F696057B84683527430B4FD186C32E81F67C0EF36`;
  the INF SHA-256 was
  `EA6EDBB637E7F047CD088502E9D2C19FFE3CF244A26FB893125CCBCF194F8996`.
- Hardware result: rejected. Two independent cold GPU-enabled boots failed
  before SSH or LogonUI with `VIDEO_MEMORY_MANAGEMENT_INTERNAL` `0x10E`,
  subtype `0xB`. Both reached a completed crash dump rather than an IPI stall.
- Exact VidMm result: the persisted System event records arguments
  `0xB`, `0xffffe209aac46f28`, `0xffffffffc01e0102`, and
  `0xffffac8f0df56000`. Arg3 is
  `STATUS_GRAPHICS_ALLOCATION_BUSY`. The synchronously flushed driver record
  identifies the internal result as `STATUS_INVALID_HANDLE`: operation 11
  (`UPDATE_PAGE_TABLE`), detail 17 (`LEAF_4K`), flags zero, level zero,
  StartIndex zero, four entries, `hAllocation=NULL`, CPU-virtual update mode,
  and FirstPteVA `0x02000000`. `ZcLeaf4KValidCount` remained zero.
- Dump proof: the unique adapter diagnostic sequence is present at dump file
  offset `0x15078dbc`. The captured first PTE is valid Segment0/NX with page
  size zero, read-only/zero/large clear, raw flags low `0x11`, and physical
  byte address `0x100416e2000`. That address is 4-KiB aligned but has offset
  `0x2000` within a 16-KiB granule. The four-PTE-only source
  `agxw_pte_group_coalesce` therefore rejects this exact request before the
  process twin can replace any source identity.
- Root cause: the public failure is still the exact handleless four-PTE
  classifier path, not local-segment transfer execution, AGX firmware,
  display, or submission work. 0.1.839 required the four source PFNs to
  coalesce before replacing them with the process-owned contiguous twin.
  WDDM supplies the component 4-KiB entries for a larger GPU page but does not
  promise physical contiguity. That source-coalescing test was the only new
  four-PTE-only predicate. Its failure left `ZcLeaf4KValidCount` at zero and
  sent leaf preparation through the unchanged missing-ownership refusal.
  The next correction removes only that test; returning another public status
  would relabel the same contract violation.
- Recovery proof: `internal-storage-gpu-noacpi --no-gpu-initdata` booted with
  `ACPI\\NTAS0024\\0` absent and exposed the completed dump plus the durable
  driver record. This separates the deterministic GPU package failure from the
  independent interrupt workstream.

## 0.1.840 -- fragmented source PTEs accepted, allocation contract rejected

- Date: 2026-08-24.
- Change: remove only 0.1.839's invalid requirement that the four source PTEs
  supplied for one native page already form an aligned, contiguous 16-KiB
  physical run. Preserve the process-owned paging twin, exact request shape,
  per-PTE validation, protection checks, twin bounds, and substituted UAT
  coalescing.
- Pre-deployment verification: normal and ASan/UBSan host matrices passed, the
  portable paging suite passed 274 checks, and the strict ARM64 `/O2 /W4 /WX`,
  packed-store, stack, link, package-sealing, and artifact gates passed. The
  signed KMD SHA-256 was
  `AEEA374F9CD83BEC755735E5DD5032559F01EDA800EABD46366875022DA2E91E`;
  the INF SHA-256 was
  `78DECD678199C3518A61D7C5A6D3B5B6219BFB382A5799DAA5F8C1260E44E6F3`.
- Hardware result: negative. The cold GPU-enabled boot crossed 0.1.839's
  pre-LogonUI `0x10E/0xB` failure and loaded `ACPI\\NTAS0024\\0` as
  `Apple M2 Pro GPU`, `0.1.840.0`, `CM_PROB_NONE`, but never rendered a GPU
  frame. DWM repeatedly failed in `dwmcore.dll` with `0x889800B0`, and the
  interactive D3D11 probe failed `D3D11CreateDeviceAndSwapChain` with
  `0x887A002D` before its first submission. The panel remained black.
- Boundary proof: the exact v138 record remained unpoisoned with zero TDR,
  firmware-down, completion-poison, `SubmitCommand`, and `FLIP_PRESENT`
  activity. It recorded 536 native-local-eligible allocations totaling
  35,127,296 bytes, but zero local native leaves. Every KMD
  `DxgkDdiCreateAllocation` completed successfully (`CREATE_ALLOCATION_FAILURE
  count=0`), while Honeykrisp's `D3DKMTCreateAllocation2` failure funnel logged
  422 identical `E_INVALIDARG` results from Vulkan ICD RVA `0x000f7510`.
  Disassembly maps that return site exactly to the failed `CreateAllocation2`
  call in `d3dkmt_create_allocation`.
- Root boundary: VidMm rejects the newly returned local-segment allocation
  description after the KMD DDI succeeds. This is not a paging, firmware,
  preemption, submit, scanout, or IPI failure. Shadow ingress nevertheless
  reached 732,217,344 bytes while DWM retried device creation, so the native
  segment has not removed any copy traffic yet. The next iteration must fix
  the segment/allocation descriptor contract and prove actual local residency;
  boot success alone is not acceptance.

## 0.1.841 -- deprecated application-target hypothesis rejected

- Date: 2026-08-24.
- Change: set `ApplicationTarget` on the local memory segment. This tested the
  hypothesis that 0.1.840's application allocations failed because segment 2
  was classified in `LocalBudgetGroup` but not enrolled as an application
  allocation target. No other driver or user-mode byte changed.
- Pre-deployment verification: the strict ARM64 build, packed-store, stack,
  link, package completeness, catalog, and signed-package checks passed. The
  package pinned all five user-mode files to the exact 0.1.840 hashes. The
  signed KMD SHA-256 was
  `8D42DE6B85CE137E366C1B82EECE036B8A9F81FF7CF668F4EEC54AD1D0D5E41A`;
  the INF SHA-256 was
  `F97B274B202FF61C707911F8ADCF426FDB454A575AFFE1EF879D3ABEEC65F704`.
- Hardware result: rejected. The cold GPU boot loaded 0.1.841 from
  `oem24.inf`, rendered no frame, and left `ACPI\\NTAS0024\\0` at
  `CM_PROB_FAILED_POST_START`. DWM stayed responsive on the inherited black
  display path, but the failed adapter could not answer the v138 diagnostic
  escape. This is an adapter-start contract failure, not a submit, present,
  firmware, or TDR result.
- Root cause: `ApplicationTarget` is deprecated on this WDDM generation and
  does not repair budget-group membership. Target `dxgmms2` verifies
  `LocalBudgetGroup` and `NonLocalBudgetGroup`, not `ApplicationTarget`. The
  actual 0.1.840 allocation descriptor advertises both segments 1 and 2 in
  `SupportedWriteSegmentSet`, while segment 2 is local-budgeted and segment 1
  belongs to neither group. The target binary contains the exact rejection:
  `An allocation specifies budget and non-budget segments in its supported
  segment set`. The next iteration removes the deprecated bit and classifies
  the system-memory aperture as `NonLocalBudgetGroup`, leaving the reserved
  segment in `LocalBudgetGroup`.

## 0.1.842 -- budget groups accepted, virtual fill unimplemented

- Date: 2026-08-24.
- Change: remove the deprecated `ApplicationTarget` flag and classify aperture
  segment 1 as `NonLocalBudgetGroup`. Segment 2 remains the only
  `LocalBudgetGroup`. This gives every segment in an allocation's supported
  write set exactly one VidMm budget class.
- Pre-deployment verification: the strict ARM64 `/O2 /W4 /WX` build,
  packed-store, stack, link, catalog, package-sealing, and artifact checks
  passed. The package kept all five user-mode files byte-identical to 0.1.840.
  The signed KMD SHA-256 was
  `71AAB47328B9314E927445887B739F0AE968CE58572036CA4BEB0708D171C081`;
  the INF SHA-256 was
  `F8B140656754A1FF3BF479BF9AB9730AE05B2058B2D67F013FAB61E307AD8D20`.
- Hardware result: rejected after crossing the 0.1.840 allocation boundary.
  The cold GPU boot rendered no frame and stopped before SSH or LogonUI with
  `VIDEO_MEMORY_MANAGEMENT_INTERNAL` `0x10E`, subtype `0xB`. This was a
  completed Windows bugcheck, not an IPI stall.
- Exact crash proof: the matching live kernel's `KiBugCheckData` contains
  arguments `0xB`, `0xfffffe017b6aa1a0`,
  `0xffffffffc01e0102`, and `0xffff8c877cf31000`. Arg3 is
  `STATUS_GRAPHICS_ALLOCATION_BUSY`. The live AGXW adapter was found through
  `PoolBigPageTable` by its `AGXW` tag, exact `0x5B000` rounded allocation
  size, and identity magic at the pinned `0x53C0` offset.
- Driver record: `PagingFailureCount=1`, internal status
  `STATUS_NOT_SUPPORTED`, operation 9 (`DXGK_OPERATION_VIRTUAL_FILL`), and no
  poisoned state. The preceding accepted local leaf describes one valid
  Segment-2 allocation page at GPU VA `0x08000000`; its allocation size and
  fill size are both 64 KiB, and the requested byte pattern is zero.
- Root cause: the corrected budget topology let VidMm create and place the
  allocation in native local memory. VidMm then followed the documented GPUVA
  residency sequence with `UPDATE_PAGE_TABLE`, `FLUSH_TLB`, and
  `VIRTUAL_FILL`. `AgxwBuildPagingBuffer` implemented the first two but had no
  operation-9 case, so its default branch returned `STATUS_NOT_SUPPORTED`.
  The public boundary converted that to `STATUS_GRAPHICS_ALLOCATION_BUSY`.
  Target dxgmms2 treats that error as invalid for this must-succeed fill and
  issued `0x10E/0xB`. The next iteration must execute the fill against the
  exact process, allocation, GPU-VA, physical-binding, and cache-class proof;
  changing the return code would only rename the same missing operation.

## 0.1.843 -- native-local fill built, startup mailbox ownership failed

- Date: 2026-08-24.
- Change: implement operation 9 (`DXGK_OPERATION_VIRTUAL_FILL`) for an exact
  process-qualified native-local allocation. The implementation proves the
  live paging context, allocation generation, complete 16-KiB GPU-VA binding,
  contiguous allocation-relative AGBP physical range, and exact WB/WC cache
  class before filling through a bounded temporary physical mapping.
- Pre-deployment verification: normal and ASan/UBSan host matrices passed,
  the direct-binding suite passed 193 checks, and the strict ARM64
  `/O2 /W4 /WX`, packed-store, stack, link, catalog, package-sealing, and
  artifact checks passed. The signed KMD SHA-256 was
  `45B78E96B4E5A2F49136087F6E184211397B1BF17F93C91C982C426B44709A89`;
  the INF SHA-256 was
  `C0F370F58540FD6D58B64214828E661AD2AD8B6F75C089109B7A0A2107B26D9F`.
- Hardware result: negative before the first DWM allocation. The cold GPU
  boot loaded `oem24.inf`, reported `Apple M2 Pro GPU`, version `0.1.843.0`,
  and completed AGX firmware plus DCP takeover, but rendered no frame. The
  devnode later entered `CM_PROB_FAILED_POST_START`; no bugcheck, TDR event,
  or new crash dump was produced.
- Boundary proof: the v138 diagnostic record contains zero allocations,
  paging operations, direct bindings, native-local leaves, accepted submits,
  and completion notifications. Submit/render payload fields retain the
  `0xEEEEEEEE` initialization sentinel. Therefore the new VirtualFill path was
  never entered and cannot be the cause of this boot failure.
- Exact failure: the raw AGX mailbox ISR received 8,304 messages and entered
  62,069 times before the first submit. Its 8,192-entry usable software ring
  overflowed with `mailbox_overflow=1`, then set `mailbox_poisoned=1` and
  retired firmware first at `AppleAgxWddm.c:461`. Application-ring high-water
  and drain counters remained zero, proving the PASSIVE runtime consumer never
  received even the first retained message. Completion and display-flip poison
  are downstream PnP-stop effects.
- Root cause: `MailboxQuiescing` is initialized set and remains set across the
  entire embedded DCP start. The ISR must drain the level-sensitive hardware
  FIFO during that interval, but the same gate suppresses its DPC/worker
  handoff; the worker also refuses service while `Started` is false. Once AGX
  firmware has completed RTKit boot and KickFW, it can publish event doorbells
  throughout the comparatively long DCP takeover. Those messages therefore
  accumulate only in the bounded raw retry ring until it overflows. Asahi
  services RTKit receive traffic continuously after boot instead of deferring
  it behind an unrelated display-start transaction. The next iteration must
  transfer mailbox ownership from synchronous boot polling to the runtime
  worker immediately when the AGX hardware transaction succeeds, while keeping
  public WDDM submission admission closed until the full StartDevice commit.

## 0.1.844 -- early mailbox ownership fixed, virtual transfer unimplemented

- Date: 2026-08-24.
- Change: open the runtime RTKit receive worker as soon as the AGX hardware
  transaction commits, before the independent DCP start. Retained-start
  rollback now aborts, drains, and acknowledges that worker before sleeping
  RTKit; a failed close keeps the mapped hardware awake and poisons recovery
  instead of tearing resources out from under an active consumer.
- Pre-deployment verification: normal and ASan/UBSan host matrices passed
  twice, along with the strict ARM64 `/O2 /W4 /WX`, packed-store, stack, link,
  catalog, package-sealing, and artifact checks. The signed KMD SHA-256 was
  `F7C5BD1F501030BC7ACD246DFCD84771712FA2183FB7F7C4CE3199E94BAACCF7`;
  the INF SHA-256 was
  `EEDE92FD7B46748A1641D35E7E5A01A02366099E88B8DBED240E5DD16026BCCA`.
- Hardware result: the mailbox correction crossed startup but the cold GPU
  boot rendered no frame. Windows completed `VIDEO_MEMORY_MANAGEMENT_INTERNAL`
  `0x10E`, subtype `0xB`; this was neither an IPI stall nor a display-path
  freeze.
- Exact crash proof: the live `.844` adapter recorded one paging failure with
  internal `STATUS_NOT_SUPPORTED` and operation 8
  (`DXGK_OPERATION_VIRTUAL_TRANSFER`). The original dxgmms2 stack supplied
  public status `STATUS_GRAPHICS_ALLOCATION_BUSY` before calling
  `KeBugCheckEx`.
- Request proof: the captured `DXGKARG_BUILDPAGINGBUFFER` names one 24-MiB
  allocation, offset zero, local-to-system direction, source GPU VA
  `0x08000000`, destination GPU VA `0x02020000`, zero page-table addresses,
  and 4-KiB component-page flags. The immediately preceding accepted
  `UPDATE_PAGE_TABLE` populated that destination from system backing.
- Root cause: the native-local segment makes VidMm use operation 8 to evict
  an allocation through two GPU virtual aliases. The driver implemented legacy
  segment/MDL `TRANSFER` and native-local `VIRTUAL_FILL`, but its default
  paging branch rejected `VIRTUAL_TRANSFER`. The fail-closed boundary correctly
  translated the internal refusal, and dxgmms2 correctly treated the missing
  must-succeed transfer as fatal. The next iteration must execute the copy only
  after proving both virtual aliases, the exact allocation-relative page, the
  local AGBP range, and the system shadow or direct backing for the same live
  process VM.

## 0.1.846 -- virtual fill restored, transfer refused on the rootless context

- Date: 2026-08-24.
- Change: `0.1.845` replaced the fill path's process lookup with a strict
  device lookup that additionally demands a companion registration, a non-system
  device, and a live user `VmId`. `VIRTUAL_FILL` never needed any of that: it
  resolves every leaf through the direct-binding registry keyed by
  (process, allocation), not through a UAT root. This iteration reinstates the
  hardware-proven `0.1.844` permissive process lookup for fills, keeps the strict
  device lookup for transfers, and records the refusing context class in
  `PagingFailureDetail`.
- Pre-deployment verification: full normal and ASan/UBSan host matrices passed
  (including 706 completion checks, 11,553 submit-resolution checks and 1,375
  context checks), plus the strict ARM64 `/O2 /W4 /WX /kernel` build, packed-store,
  stack, link, catalog and package-sealing gates. All five user-mode binaries were
  proven byte-identical to `0.1.844`/`0.1.845` modulo the Authenticode blob, so the
  KMD was the only variable.
- Hardware result: partial pass. The `VIRTUAL_FILL` bugcheck is gone. The cold GPU
  boot reached SSH, then bugchecked once on the *eviction* path instead.
- Exact crash proof: the live adapter recorded `PagingFailureCount=1` --
  a single refusal for the whole boot -- with `PagingFailureOperation=8`
  (`DXGK_OPERATION_VIRTUAL_TRANSFER`), `PagingFailureStatus=0xC0000008`
  (`STATUS_INVALID_HANDLE`) and `PagingFailureDetail=122`. The symbolized dxgmms2
  stack is `VIDMM_DEVICE::Resume -> PageInDeviceInternal -> PageInFaultedAllocation
  -> PageInOneAllocation -> PageInAllocation -> EvictAllReclaimedAllocation ->
  EvictResources -> EvictResource -> TransferToSystem -> TransferMemory ->
  TransferMemoryFast -> MemoryTransfer -> MemoryTransferInternal ->
  MemoryTransferUsingGpuVaWorker -> CompleteBuildPagingBufferIteration`. The
  observed `0x2B PANIC_STACK_SWITCH` is secondary: `KeBugCheck2` executed
  `RtlpBreakWithStatusInstruction` with no kernel debugger attached, and the
  resulting raise-during-unwind loop overran the kernel stack. The first bugcheck
  is the real one.
- Root cause: detail 122 decodes as `VIRTUAL_TRANSFER_NO_DEVICE + 2`, so the
  refusing SystemContext was classified `AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL`.
  The same boot counted `AgxwVaClsCompanion=0` against `AgxwVaClsGlobal=5676`:
  VidMm issues *every* virtual paging operation through the adapter-global paging
  context, and that context is deliberately rootless. `paging_device->VmId` is
  therefore never available, so `0.1.845`'s transfer design -- walk both GPU
  virtual aliases through a user UAT root selected by the paging device's VmId --
  rests on a premise this system never satisfies. The next iteration must resolve
  both transfer aliases the way the proven fill does, through the
  (process, allocation) direct-binding registry, and must not require a user VM.

## 0.1.847 -- first desktop frame; eviction transfer refused internally

- Date: 2026-08-24.
- Change: stop requiring a user page-table root for `DXGK_OPERATION_VIRTUAL_TRANSFER`.
  `VmId == 0` is now lawful and means "the adapter-global paging context issued
  this", which 0.1.846 proved is the only shape this hardware produces. With no
  root to walk, each side resolves the way the proven fill path already does:
  the local alias through the (process, allocation) direct-binding registry, and
  the system alias through the allocation's own shadow record at
  `AllocationOffsetInBytes / 16 KiB`, falling back to direct system backing. Both
  facts were already required to agree with the walked address, so deriving them
  is equivalent to discovering them, minus a root that does not exist.
- Pre-deployment verification: full normal and ASan/UBSan host matrices plus the
  strict ARM64 `/O2 /W4 /WX /kernel` build. All five user-mode binaries were again
  proven byte-identical to `0.1.844`-`0.1.846` modulo the Authenticode blob.
- Hardware result: major progress, not yet a pass. The GPU devnode started clean
  (`CM_PROB_NONE`), DWM launched, and **the desktop rendered** -- the first frame
  since the `0.1.845` regression. No bugcheck: a later `abg hv state` showed all
  ten CPUs idle, `HCR.FMO` set on every one, `ipi_sr=0`, healthy timers and
  advancing captures, so this was neither an IPI stall nor a wedge. DWM then froze
  on that frame while the hardware cursor kept moving.
- Exact proof: immediately after boot the adapter recorded `PagingFailureCount=0`
  with `AgxwVaPkVirtCount=AgxwVaCompleted=2` -- the native-local paging path
  completed end to end for the first time. The freeze coincided with the count
  rising to 1: `PagingFailureOperation=8`, `PagingFailureStatus=0xC0000225`
  (`STATUS_NOT_FOUND`), `PagingFailureDetail=0`.
- Root cause (partial): detail 0 rules out the dispatch-level refusal added in
  0.1.846, so the transfer was entered and an internal resolution came up empty.
  `STATUS_NOT_FOUND` can only originate from a direct-binding lookup miss, on
  either the local or the system side, and the driver did not record which. That
  ambiguity is the whole remaining gap, so 0.1.848 tags all fourteen refusal
  points in the side resolver with a side-and-step detail code.

## 0.1.849 -- eviction transfer executes; paging failures reach zero

- Date: 2026-08-24.
- Change: walk the paging context's own page tables. `0.1.848` named the last
  refusal exactly -- detail 143 = system side, `SHADOW_ABSENT` -- and that decoded
  to a real architectural gap: an eviction destination is plain VidMm system
  memory that the allocation has never owned, so no shadow record and no direct
  binding can describe it. The only thing that does is the PTE the preceding
  `UPDATE_PAGE_TABLE` wrote. The adapter-global paging context has no TTBAT slot,
  but it does own page tables and the driver already records the root those same
  transactions published, so this iteration adds `ntasi_agx_uat_walk_root()` to
  the portable UAT core -- the identical L1 -> L2 -> L3 descent with the root
  supplied instead of looked up -- and resolves both transfer sides through it.
  The binding and shadow paths remain as corroboration and as the fallback for a
  process whose root is not yet published. The authenticated PTE reader is
  unchanged, so the address authority widened without widening readable memory.
- Pre-deployment verification: a new portable test proves the root walker agrees
  with the TTBAT walker page for page on the same mock tables, and stops at the
  same invalid entry; both AppleAgxWddm (normal + ASan/UBSan) and AppleAgxGpu
  (26/26 suites) host matrices pass, plus the strict ARM64 `/O2 /W4 /WX /kernel`
  build. UMD binaries unchanged, so the KMD was again the only variable.
- Hardware result: PASS for the paging contract. The GPU devnode started clean,
  DWM and a single explorer came up, and the adapter reports
  `PagingFailureCount=0` with `PagingFailureStatus=0` -- the first boot with no
  paging refusal at all. `LOCAL_SEGMENT` recorded `transfer_out=134217728` and
  `transfer_in=134217728` over 20,023 transfer maps, so evictions and page-ins
  now execute in both directions instead of being refused.
- Open: performance, not correctness. A 63-second idle-desktop delta measured
  9.30 ms per submit, of which read-set sync is 2.98 ms and the per-page cache
  flush inside it is 2.27 ms across 1,715 pages per submit. Idle produced only 11
  submits and 1 present in that window, so the interactive cost still needs a
  loaded measurement before the next optimization is chosen.

## 0.1.850 -- submit resolution cache was full, not cold: 9.30 -> 5.82 ms/submit

- Date: 2026-08-24.
- Measurement that found it: the live desktop reported `occupancy=5734`, which
  is exactly `AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT` (8192 * 7/10). The cache was not
  missing because it was cold; it was pinned full. The downstream counters follow
  from that one fact: 225,699 `load_reject`s, each returning an invalid token,
  which forced 195,692 ownership-cache bypasses and left 371,844 lookups falling
  through to a full `AgxwDirectBindingClassifyLocked`. A large submit filled the
  table early and then ran every remaining page down the expensive path.
- Change: raise `AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY` from 8192 to 32768,
  lifting the usable load limit from 5,734 to 22,937 entries. Cost is 2.25 MB of
  paged pool for the VA and owner tables combined. Nothing else changed.
- Pre-deployment verification: full normal and ASan/UBSan host matrices (the
  resolution suite itself scales with capacity and now runs 45,959 checks), plus
  the strict ARM64 `/O2 /W4 /WX /kernel` build. UMD binaries unchanged.
- Hardware result: PASS, and the sizing is now evidence-backed rather than
  guessed. `load_reject`, `bypass` and probe `exhaust` all went to zero, and the
  occupancy high-water settled at 19,190-19,207 -- comfortably under the new
  limit, but more than three times the old one, so 8192 was never going to hold
  this working set.
- Cost, measured two independent ways that agree: a 60-second idle-desktop delta
  moved the submit from 9.304 ms to 5.816 ms (-37%), and the boot-inclusive
  average moved 9.65 ms to 5.83 ms. The per-page cache flush inside read-set sync
  fell from 2.265 ms to 0.533 ms across 1,715 -> 882 pages per submit. Paging
  failures stayed at zero and DWM plus a single explorer came up clean.
- Next: `exact_classify` is still 5,520 per submit and the direct-class cache
  hits only 9,139 times against 403,190 misses, so the class result is being
  recomputed even when the VA entry is present. That is the next target.

## 0.1.851 -- a walked eviction destination needs no registry entry

- Date: 2026-08-24.
- Finding: `0.1.850` ran clean from boot but recorded a single paging refusal
  after roughly forty minutes of uptime -- operation 8, `STATUS_NOT_FOUND`,
  detail 140. That decodes to system side, `BINDING`, which is a strictly later
  step than `0.1.848`'s detail 143 (`SHADOW_ABSENT`): `0.1.849`'s root walk now
  resolves the destination correctly, and it is the validation afterwards that
  refuses it.
- Root cause: the system-side branch still required the walked physical address
  to also appear in the direct-binding registry. An eviction destination can
  never satisfy that. VidMm hands the driver plain system memory the allocation
  has never owned, so no shadow record and no binding describes it -- which is
  precisely why the root walk exists.
- Change: when the address came from the authenticated root walk, a missing
  registry entry is no longer fatal. A registry hit is still cross-checked when
  present, and the partition rule still holds absolutely: a system side may never
  name AGBP local memory. The walk runs over page tables this driver exclusively
  owns under DeviceLock, rooted at a physical address the driver published,
  through a reader that admits only retained hardware table twins, so the PTE is
  the authority and the registry is corroboration rather than a precondition.
- Pre-deployment verification: full normal and ASan/UBSan host matrices plus the
  strict ARM64 `/O2 /W4 /WX /kernel` build. UMD binaries unchanged.
- Hardware: deployed and booted clean; the GPU devnode started, DWM and a single
  explorer came up. Soak result for the eviction path recorded separately.

## 0.1.851 soak + the benchmark was measuring nothing

- Date: 2026-08-24.
- Soak: `0.1.851` held `PagingFailureCount=0` across the whole session, with
  ~129 MiB evicted and ~129 MiB paged back in over 20,604 transfer maps. The
  eviction path that refused in `0.1.848`, `0.1.849` and `0.1.850` now executes.
- Tooling defect found and fixed: the triangle benchmark on the guest predated
  the retry that drops `D3D11_CREATE_DEVICE_DEBUG`, so every run failed
  `D3D11CreateDeviceAndSwapChain` with `DXGI_ERROR_SDK_COMPONENT_MISSING`
  (0x887A002D), created no device, spun its frame loop against nothing and
  reported "APP 481.15 fps". Every loaded number taken through it was fiction.
  `tools/gputriage/build-triangle-macos.sh` now builds it from source with
  `-DNDEBUG` so the flag is never requested and the copy cannot go stale again.
- First honest loaded baseline (`0.1.851`, 600 frames, 24.8 s):
  app **24.21 fps**, panel **20.05 presents/s** against a 60 Hz target, 1,126
  submits (45.4/s). Submit cost is **1.949 ms**, which is only **8.9% of one CPU
  core** -- the submit path is no longer what caps this workload. Per submit:
  459 pages walked, 410 flushed, 0.65 MB of shadow copy-in, zero load rejects.
- Where the ceiling actually is: presents, completions and every DCP transaction
  all sit at exactly 20.05/s, and `DISPLAY_WORKER_BREAK.pending_present` fires
  once per present. The display path is deliberately depth-1 -- the worker will
  not start another physical flip until the exact completed PresentId has been
  reported to dxgkrnl, because there is only one retained MPO3 completion slot.
  Depth-1 alone does not explain 20 Hz though: one flip is taking ~50 ms where a
  60 Hz vblank is 16.7 ms. `DISPLAY_WORKER_BREAK.no_slot` also fires once per
  present but is benign -- it is the worker's normal "queue drained" exit.
- Next: the driver has no present round-trip instrumentation, so the ~50 ms is
  currently unattributed. Stamp QPC at flip push and at completion before
  changing anything about flip depth.

## 0.1.852 -- NEGATIVE: display DPC edge fix changed nothing, reverted

- Date: 2026-08-24.
- Hypothesis (from analysis, not measurement): `AgxwInterruptRoutine` published a
  scheduler DPC request on every claimed DCP ISR, and because vector 935 is
  level-sensitive one DCP transaction re-enters once per message in the I2A
  FIFO, so ~17 requests per present were redundant. Predicted
  `SCHEDULER_DPC.request` would fall from ~544/s to ~210/s.
- Change tested: request the DPC only on the child's `AppleDisplayDpcQueued`
  0->1 edge, with a residual-level re-arm at the DPC tail.
- Hardware result: **no effect whatsoever.** Requests 22.55/present against a
  22.28/present baseline; `entry` 18.49 vs 18.23; `queue[2]` 4.01 vs 4.01.
  Frame rate 21.1 presents/s against a 20.8 baseline, inside the +/-4% run-to-run
  spread. The attribution was simply wrong -- those requests do not come from
  where the analysis said they did.
- Also corrected: the original "544/s" figure came from the BROKEN benchmark run
  whose window was 1.247 s. The real loaded rates are request 420.7/s,
  entry 344.3/s, coalesced 0.7/s. So dxgkrnl is NOT coalescing these away --
  344/s are real DPC dispatches -- but removing the display ISR's share did not
  reduce them, so that share was not the source.
- Reverted rather than kept. It alters ISR/DPC edge semantics, which is
  wedge-risk territory, for zero measured benefit.

## 0.1.853 -- present round trip measured: 79.6% is outside this driver

- Date: 2026-08-24.
- Change: per-stage QPC instrumentation partitioning one present into seven
  stages that sum to the queue-to-queue round trip, plus isolated thread-wake
  latencies. Diagnostics v139 (13736 bytes). No behaviour change.
- Loaded result (600-frame triangle, 22.36 presents/s, 51.2 ms round trip):

  | stage | ms/present | share |
  |---|---|---|
  | turnaround (outside the driver) | 40.77 | **79.6%** |
  | dcp | 5.09 | 9.9% |
  | retire | 4.25 | 8.3% |
  | map | 0.60 | 1.2% |
  | queue | 0.034 | 0.1% |
  | drain | 0.019 | 0.0% |

- The driver's own cost is ~10.4 ms/present, of which the d589 vblank wait is
  4.76 ms and is irreducible.
- **The wake-hop theory is refuted.** Measured wake latencies: flip worker
  0.020 ms, vsync worker 0.023 ms, DCP ring 0.023 ms, DPC 0.006 ms. At 17 DPC
  wakes per present that is ~0.1 ms total, not the ~4 ms/hop the analysis
  predicted. Scheduling is not the cost.
- Everything else in the display path is healthy: `vsync notify` 137/s (full
  120 Hz panel rate reaching dxgkrnl), `coalesced` 0, `sync_busy` 0,
  `retire_vblanks` exactly 1.00/present, `src_watchdog` 0.
- **Decisive follow-up:** the benchmark called `Present(1, 0)`, i.e. vsync
  throttled, so its fps could never exceed the compositor's cadence. Added a
  `--sync` option and re-ran: `sync=1` gave 23.55 fps, `sync=0` gave 24.38 fps.
  Removing the throttle entirely changed almost nothing, so the 40.77 ms
  turnaround is **not vblank pacing** -- the producer is blocked on something
  real.

## 0.1.854 -- measure submit -> terminal completion

- Date: 2026-08-24.
- Rationale: 0.1.853 proved the wait is real and outside the present path, and
  the one latency this driver owns and had never measured is how long a
  submitted command takes to report terminal completion -- exactly what a
  blocked producer waits on. `SUBMIT_PERF_WAIT barrier` is not it (28 sleeps
  across ~1100 submits).
- Change: stamp QPC on the submit DDI's successful return, keyed by
  `SubmissionFenceId`; close the interval in the terminal-completion notify,
  which knows the fence but not the owner slot. The slot is validated on an
  exact fence match and retired fence-first, so a wrap or reuse yields no sample
  rather than a fabricated one, counted as `unmatched`. Diagnostics v140
  (13768 bytes), adapter 0x5a488 -> 0x5b0a8. No behaviour change.
- Gates: strict ARM64 `/O2 /W4 /WX /kernel` build, full normal and ASan/UBSan
  host matrices, probe rebuilt and version/size triple consistent.
- Hardware: pending -- target machine was unavailable when this was built.

## 0.1.854/0.1.855 -- the bottleneck located: 4.35 vblanks per present, we own 1.25

- Date: 2026-08-24. Panel is 120 Hz, so one vblank is 8.33 ms.
- **submit -> terminal completion: 1.858 ms mean**, 1211 samples, 0 unmatched.
  The GPU retires work in under 2 ms and is idle ~92% of the run. The submit
  path is emphatically not what caps the frame rate.
- **The app is blocked, not computing.** Instrumenting the benchmark's frame
  loop: `present_ms=36.8`, `outside_ms=0.047`. It spends 99.9% of each frame
  inside `Present()`.
- **DXGI's own accounting names the cost exactly: 4.35 refreshes per present**
  (`FRAME_DELTA presents=370 refreshes=1611`). At 120 Hz that is 36.2 ms, which
  matches the measured Present block time. A healthy flip is 1.
  `PresentRefreshCount == SyncRefreshCount` throughout, so each present does land
  on its target vblank -- the next one simply cannot start for 4.35 refreshes.
- Driver share of that loop is 1.25 vblanks (10.4 ms): 4.76 ms waiting for DCP to
  confirm the swap at a vblank (inherent -- a flip can only land at one) and
  4.25 ms waiting for the next vsync tick to carry the retirement, plus 0.6 ms
  map and ~0.05 ms queue/drain. The remaining ~3.1 vblanks are dxgkrnl/DWM.
- **Four candidate fixes tested and rejected on evidence, before writing code:**
  - *Vsync pacing.* `--sync=0` removes the throttle entirely: 23.55 -> 24.38 fps.
    Not the cause.
  - *Buffer starvation.* Sweeping `BufferCount` 2/3/6/12 gives 36.50/36.50/37.66/
    36.73 ms. Flat. (Steady-state average must equal the consumer's period at any
    queue depth, so this only confirms the compositor paces the app.)
  - *Raising `max_outstanding_presents` above 1.* `DISPLAY_FLIP_SLOTS busy=0
    ready=0 deferred=0` and `DCP_TX depth=0/0 overlap=0` under full load: our flip
    queue never accumulates, so dxgkrnl is not offering a second present and
    deepening our pipeline would buy nothing. This would have been an expensive
    and risky change for zero gain.
  - *Moving the DCP ring worker off `DelayedWorkQueue`.* The in-tree comment
    flags it as the low-priority boundary every A407/A408/D589 waits out, but
    measured `DCP_WAKE.ring` is 0.023 ms mean. Three hops cost ~0.07 ms/present.
    Not the 4 ms it looked like.
- **Throughput headroom exists.** Two concurrent triangles delivered 800 frames
  in 17.58 s -- 45.5 fps aggregate, each app still ~23 fps. A single present
  chain cannot fill the pipeline; this is per-chain latency, not a global
  throughput wall.
- 0.1.855: raise the submit resolution cache 32768 -> 65536. Occupancy under load
  was 22163 against a 22937 limit (96.6% of the cliff that cost 3.5 ms/submit in
  0.1.850). Now 20411 against 45874 (44.5%), max probe 14 -> 8, `load_reject` and
  `exhaust` both 0. Frame rate unchanged at 22.5 presents/s as expected -- this is
  insurance against a measured cliff, not an fps fix.
- Next: the ~3.1 vblanks outside the driver are gated by the present model. This
  driver reports WDDM 2.1 and deliberately claims `SupportMultiPlaneOverlay =
  FALSE` (0.1.591) because claiming TRUE stopped presents reaching the driver at
  all. The MPO2/MPO3 handlers are registered but never consulted. That is the
  structural lever, and it needs its own careful iteration.

## 0.1.856 -- NEGATIVE: phase-locking the vsync notification to the real swap made it worse

- Date: 2026-08-25.
- Hypothesis, and it was a good one on paper: for a legacy flip the retirement
  cookie reaches dxgkrnl only on a tick of the free-running vsync timer. That
  timer runs at the panel period but at an arbitrary phase, so a cookie latched
  just after a tick waits nearly a whole period. Measured on 0.1.855:
  `present_stage_retire` 4.25 ms mean with `retire_vblanks` exactly 1.00 per
  present -- half a period on average, purely from phase. The driver's own code
  says it plainly: "the retirement cookie is now latched, but dxgkrnl has NOT
  been told: for a legacy flip that only happens on the next tick of the
  free-running vsync timer."
- Change tested: publish the vsync notification immediately when DCP confirms the
  swap (which IS the real vblank), and re-arm the periodic timer from that
  instant so the notification is moved rather than duplicated and the long-run
  rate stays the panel rate.
- Hardware result: **a clear regression.** `refreshes_per_present` rose from 4.35
  to 4.87 and 5.01 across two runs; app fps fell from ~24 to 22.18 and 20.95;
  `present_ms` rose from 36.6 to 39.9 and 41.2.
- Reading: DWM's frame pacing depends on the vsync signal arriving on a
  *predictable cadence*, not on each notification being individually as prompt
  as possible. Re-phasing the timer on every present makes the interval between
  notifications irregular, and DWM responds by backing off. Promptness of one
  cookie is worth less than regularity of the whole train.
- Reverted. 0.1.855 remains the best build.

## Where the present loop actually stands (measured, 0.1.855)

- 4.35 panel refreshes per present at 120 Hz = 36.2 ms, confirmed independently
  by DXGI's own `PresentRefreshCount` delta and by the app's `Present()` block
  time (36.6 ms, against 0.047 ms doing everything else).
- Driver share: **1.25 vblanks** -- `dcp` 5.09 ms (of which the d589 swap wait is
  4.76 ms and is irreducible: a flip can only land at a vblank), `retire` 4.25 ms,
  `map` 0.60 ms, `queue`+`drain` 0.05 ms.
- dxgkrnl/DWM share: **~3.1 vblanks**, which is consistent with a standard
  composed-windowed present pipeline. Nothing measured suggests the driver is
  making DWM slow: vsync reaches dxgkrnl at the full panel rate with zero
  coalesced and zero refused ticks, `retire_vblanks` is exactly 1.00, the flip
  queue never accumulates, and `src_watchdog` is 0.
- GPU: submit -> terminal completion 1.858 ms, idle ~92% of a run.
- Aggregate headroom is real: two concurrent apps delivered 800 frames in 17.58 s
  (45.5 fps aggregate) while each still ran at ~23 fps, so a single composed
  present chain cannot fill this pipeline and the ceiling is per-chain latency,
  not throughput.
- Four further candidates were tested and rejected on evidence: vsync pacing
  (`--sync=0` changes nothing), buffer starvation (2/3/6/12 buffers all ~36.5 ms),
  deepening `max_outstanding_presents` (our flip queue never accumulates, so
  dxgkrnl is not offering a second present), and the DCP ring worker's
  `DelayedWorkQueue` hop (measured 0.023 ms, not the 4 ms the in-tree comment
  implies).
- MPO is a dead end for this workload and was abandoned: the MPO3 handlers are
  implemented, registered, inside the `WDDM2_1` guard we satisfy, and
  `SupportMultiPlaneOverlay` is TRUE -- yet `MPO checks=0`. dxgkrnl never asks,
  because MPO only applies when a surface can go straight to the panel, which a
  composed window never can. (`MPO_POLICY allow_flip=0` is a dead tunable: read
  from the registry, never used to gate anything.)

## 0.1.857 -- native-page binding index: submit cost 1.672 -> 1.348 ms (-19.4%)

- Date: 2026-08-25.
- New measurement first. The windowed triangle issues ~39 submits/s, so submit
  cost is 7.6% of a core there and simply cannot be seen. A game at 60 fps with
  16 submits/frame issues 960/s, which at the old 1.95 ms is 187% of a core --
  the driver is over budget before the game does any work of its own. Added
  `--submits=N` to the sample (N extra draw+Flush pairs per frame, a Flush being
  what turns queued work into a real kernel submission) so the path that
  actually limits games is measurable. Cost per submit is then simply
  `(present_ms(N) - present_ms(0)) / N`.
- Baseline on 0.1.855: 36.493 -> 63.243 ms at 16 submits/frame = **1.672
  ms/submit**, independently corroborating the 1.949 ms the driver's own
  counters report.
- Change: index direct bindings by native 16-KiB page instead of by four 4-KiB
  PFNs. Every binding's physical address is 16-KiB aligned, so its four PFNs are
  an aligned group `(pa>>12)+0..3`; aligned groups are disjoint and the four
  per-subpage entries were provably identical at all times, so keying by
  `pa>>14` carries identical information in one entry.
  `AgxwDirectBindingClassifyLocked` goes from five random probes into
  multi-megabyte tables to one, on ~1330 classifies per submit. No check is
  weakened: the conflict question is decided by the same two counters and the
  torn-index STALE checks still run on the entry that is found.
- Correctness: a randomised 4000-step publish/rebind/remove workload mirrored
  against a brute-force model that reasons in 4-KiB PFNs and never assumes the
  collapse, asserting every lookup outcome and class agrees, plus asserting the
  workload actually produced cross-class aliases and shared pages. Mutation
  tested: making the conflict check one-sided fails the new test on its own.
- Hardware: 37.838 -> 59.413 ms at 16 submits/frame = **1.348 ms/submit**, a
  19.4% reduction. Frame rate under that load 14.14 -> 15.07 fps. `agxw-direct-
  binding` passes 4198 checks; full normal and ASan/UBSan matrices green.
- Deploy note: the GPU devnode can be disabled with `Disable-PnpDevice`, live
  deployed onto, re-enabled and cold booted -- one boot cycle instead of two.

## 0.1.858 -- NEGATIVE: per-clean-range derived proof regressed submit cost

- Date: 2026-08-25.
- Change tested: replace the submit-wide arming of the v5 clean-set proof with a
  per-range bitmap, so one clean range that the census skipped (a BO retired
  between the UMD census and the DDI callback, a documented normal race) no
  longer disarms the derived-range fast path for every other range in the submit.
- Hardware: **a consistent regression.** Three measured pairs gave 1.751, 1.791
  and 1.648 ms/submit (mean ~1.73) against 0.1.857's 1.348. Reverted as 0.1.859,
  which re-measured at 1.512 and 1.261 (mean ~1.39), back at the 0.1.857 level.
- Reading: the per-range bookkeeping costs more than the coverage it recovers on
  this workload. The predicted win was conditional on `SUBMIT_PERF_READ unmapped=`
  being nonzero per submit; it evidently is not, which the agent that wrote it
  explicitly flagged as the falsifying condition.
- Measurement note: run-to-run spread on this benchmark is about +/-10%, so a
  single pair cannot resolve changes smaller than ~15%. Median of three pairs
  from here on.

## 0.1.860 -- firmware barriers replace the synchronous prior-event wait

- Date: 2026-08-25.
- Root cost: 0.1.859 spent 0.761 ms/submit in preflight, of which the counted
  prior-event retirement wait consumed 0.727 ms. The CPU submit thread slept
  until prior fragment/compute work retired before it admitted the next job,
  even though the command stream already carries the exact AGX firmware
  barrier for that dependency.
- Change: snapshot the queue's prior events, build the plan, and reserve the
  dependent submission under one uninterrupted `DeviceLock` epoch. This is the
  Asahi model: an in-flight prior event is represented by a firmware barrier,
  not a CPU admission fence. `ntasi_agx_queue_prepare` creates the prepared
  record before any later lock drop, and `release_idle_slots()` refuses to
  release the snapshotted source slot while that record exists.
- Performance: three 300-frame submit-heavy pairs measured 1.092, 1.132, and
  1.140 ms per extra submit, median **1.132 ms**, versus about 1.39 ms on
  0.1.859. Driver counters across 17,518 SubmitCommand calls measured **0.791
  ms/call**. Preflight fell to **0.030 ms** and `SUBMIT_PERF_WAIT barrier=0/0`.
- Stability: 17,499 kicks completed with zero timeout or failure. Paging
  failure, poison, transport wait, shadow failure, and completion poison all
  remained zero; the GPU node stayed `CM_PROB_NONE` and DWM remained alive.
- Remaining: final sync is now the largest submit phase at 0.381 ms, followed
  by backing retention at 0.233 ms. This iteration does not solve presentation
  pacing: the no-extra-submit path still delivered 21-27 fps and spent 33-40
  ms per frame inside `Present` on the verified 120 Hz panel.

## 0.1.861 -- NEGATIVE: private producer ranges are faster but incomplete

- Date: 2026-08-25.
- Change tested: DXVK marks private Honeykrisp allocations as cooperative CPU
  producers and publishes command-referenced byte ranges with
  `vkFlushMappedMemoryRanges`. Honeykrisp keeps tracked mappings for only those
  private allocations and converts the published ranges into the v5 clean set;
  shared, imported, exported, and runtime allocations remain fail-closed.
- Performance: one bounded 120-frame pair measured 36.717 ms in `Present` with
  no extra submits and 52.139 ms with 16 extra submits per frame, or **0.964
  ms/extra submit** versus 0.1.860's 1.132 ms median. Across 2,097
  `SubmitCommand` calls, KMD CPU averaged **0.519 ms/call**: backing retention
  0.237 ms, final synchronization 0.116 ms, materialization 0.050 ms,
  publication 0.049 ms, preflight 0.030 ms, and lock wait 0.026 ms. The retained
  plan pass is still 0.091 ms of final synchronization.
- Producer telemetry: the submit-heavy process reported 1,927 producer submits,
  213,598,208 precise bytes, 47,120,384 conservative bytes, 6,199 worklist
  candidates, and zero stale snapshots, full scans, or clean-vector fallbacks.
- Correctness: **hardware-negative.** The desktop remained alive with no TDR,
  poison, paging failure, or missed scanout completion, but visible rendering
  corruption appeared. The producer declaration is incomplete: DXVK's
  `DxvkAccess::Write` is an object-lifetime hazard class, not proof of a pure GPU
  write. For example, the swapchain cursor image is sampled and then tracked as
  `Write`; the generic producer helper publishes only `Read` and `Move` objects.
  Such a CPU-written allocation can therefore reach a GPU read without a clean
  range. The optimization is not a default until every ambiguous access fails
  closed while exact read sites retain their range precision.
- This also does not solve presentation pacing. The zero-extra path still spent
  **36.717 ms/frame** inside `Present`, about 27.2 fps on a verified 120 Hz mode.

## 0.1.862 -- fail closed for ambiguous producer access

- Date: 2026-08-25.
- Root cause and change: `DxvkAccess` describes lifetime hazards; its `Write`
  value does not prove that a recorded command never reads the object. Generic
  non-`None` accesses now publish the allocation's producer state, while call
  sites with proven command reads retain their exact byte ranges. This covers
  the sampled swapchain cursor image and every other ambiguous generic access
  without abandoning the 0.1.861 protocol.
- Correctness: the previously visible rendering corruption was gone in the
  hardware session. The GPU remained `CM_PROB_NONE`; DWM and Explorer remained
  responsive; 2,658 GPU completions and 510/510 scanout completions accumulated
  with zero TDR, poison, paging failure, kick timeout, kick failure, or new
  crash dump.
- Performance: one bounded 120-frame pair measured 44.339 ms in `Present` with
  no extra submits and 60.587 ms with 16 extra submits per frame, or **1.016
  ms/extra submit**. This preserves most of 0.1.861's 0.964 ms result and remains
  about 10% below 0.1.860's 1.132 ms median. Across 2,111 `SubmitCommand` calls,
  KMD CPU averaged **0.703 ms/call**: backing retention 0.170 ms, final
  synchronization 0.362 ms, materialization 0.042 ms, publication 0.043 ms,
  preflight 0.030 ms, and lock wait 0.050 ms. The fail-closed plan and render
  executable passes account for 0.207 and 0.152 ms respectively.
- Producer telemetry: the submit-heavy process reported 1,927 producer submits,
  220,381,184 precise bytes, 45,023,232 conservative bytes, 6,565 worklist
  candidates, and zero stale snapshots, full scans, or clean-vector fallbacks.
- Present remains the dominant defect. The app emitted 121 submits for 120
  frames in the no-extra run, while the whole bracket recorded 279 KMD submits
  and 140 physical flips. Roughly one app submit and two system-wide submits per
  displayed frame cannot explain **44.339 ms** spent inside `Present`.

## 0.1.863 -- native DXVK wakeups remove the timer-quantized Present stall

- Date: 2026-08-25.
- Root cause: clean ETW measured **32.159 ms** per redirected Present, of which
  18.754 ms elapsed waiting for DXVK's submission worker and 13.207 ms waiting
  for the GPU-fence notification. `DxgkPresent` itself took 0.073 ms and the app
  issued 121 producer submissions for 120 frames. Both waits were quantized to
  the 15.625-ms Windows timer tick because the lost-wake workaround polled every
  DXVK condition with `Sleep(1)`.
- Change: restore `SleepConditionVariableSRW` notification on the healthy path
  with a finite timeout retained as lost-wake recovery. Brief lock contention
  spins and yields; `Sleep(1)` remains only a rare sustained-starvation
  backstop. The original forward-progress guarantee is preserved.
- Performance: the matched 120-frame no-extra-submit run reduced Present from
  32.159 to **1.555 ms**, a **20.7x** improvement. The 16-extra-submit run
  measured 15.992 ms per Present, or **0.962 ms per extra submit**. The normal
  run completed 121 producer submissions and 229 physical flips; the driver
  stayed `CM_PROB_NONE` with caught-up submit and completion fences.
- Stability result: not yet accepted. After the first high-rate run DWM stopped
  submitting, dxgkrnl left source visibility off, and the panel was black while
  the hardware cursor remained. There was no TDR, poison, paging failure, or
  stuck GPU fence. Restarting DWM restored source visibility and presentation.
  Ten `D3DDDIERR_DEVICEREMOVED` bridge failures were recorded during the test
  process teardown and did not continue afterward. Preserve the latency fix and
  root-cause the newly exposed compositor/device-lifetime failure separately.

## 0.1.864 -- NEGATIVE: legal unaligned moves, but executable publication is late

- Date: 2026-08-25.
- Compiler change: Honeykrisp now lowers an odd-aligned 32-bit physical-register
  move into two legal 16-bit moves, ordering the halves to preserve both overlap
  directions. The Asahi compiler suite passed, including disjoint GPR, stack,
  uniform, forward-overlap, reverse-overlap, and widening controls.
- Compiler result: the former `mov1 r1` pack assertion did not recur on either
  hardware run. This fixes that invalid encoding and remains the default.
- Stability result: **hardware-negative.** The first run blacked out during a
  desktop selection drag. After a cold boot the same drag initially worked, then
  blacked out again. DWM stayed alive and the GPU firmware reported no fault,
  kick timeout, poison, or outstanding fence, but dxgkrnl left source visibility
  off and Honeykrisp accumulated 20 downstream `D3DDDIERR_DEVICEREMOVED`
  allocation failures.
- Causal KMD evidence: the first rejected submit was entry 265, stage 1104,
  `STATUS_INVALID_IMAGE_FORMAT`. The BG control stream mapped and named a valid
  nonzero code offset, but KMD read all 128 executable bytes as zero. The v5
  declared clean pass had staged direct-page publication, while the render-meta
  validator read those bytes before `AgxwDirectFlushRunFinish` published the
  batch. The later device-removal errors and visibility-off desktop are
  downstream effects. Keep the all-zero guard; publish the declared clean batch
  before any KMD indirect readback, then start a fresh batch for uncovered
  derived ranges.
- Evidence: `build/gputriage/logs-20260825-145829-864-drag-hang-2/` and the
  matching v140 `agx-probe` capture. The driver reached 1,346 completed kicks
  and 1,151 exact scanout completions before the second visible failure.

## 0.1.865 -- NEGATIVE: early publication removes stage 1104; 32-slot gate exposes stage 1003

- Date: 2026-08-25.
- Changes tested: finish the existing v5 direct-publication run before KMD
  parses indirect compute/render executables, and expand Honeykrisp's lazily
  allocated command-staging ring from two slots to 32. The odd-aligned MOV fix
  from 0.1.864 remains included.
- Ordering result: the stage-1104 BG executable rejection did not recur. The
  initial boot reached 395 completed submissions with zero submit DDI failure,
  TDR, poison, firmware-down event, or kick failure.
- Stability result: **hardware-negative.** During the first 120-frame triangle
  bracket, one DWM-owned submit failed at entry 594, stage 1003, with
  `STATUS_INVALID_IMAGE_FORMAT`. The taskbar clock then showed visible text
  corruption. DWM stayed alive and later submits completed, so this was not a
  firmware hang or device-wide poison.
- Resource result: the following submit-heavy process could not create its AGX
  queue. Honeykrisp received `E_OUTOFMEMORY`; KMD recorded `QUEUE_CREATE step=8`
  with `STATUS_INSUFFICIENT_RESOURCES`, while allocation-failure, paging-
  fallback exhaustion, TDR, poison, firmware-down, and kick-failure counters
  remained zero. That run never reached the staging-throughput measurement.
- Input-side issue on this boot: `ACPI\\NTAS0050\\0` and the Apple MTP service
  reported Started, but no live MTP VHF keyboard or trackpad children were
  published. Restarting the parent did not create them. This predates the GPU
  benchmark and is tracked as a separate preboot MTP handoff failure.
- Evidence: `build/gputriage/bench-865/post-failure-probe.txt`,
  `build/gputriage/bench-865/`, and
  `build/gputriage/logs-20260825-152402-865-staging32-stage1003/`.

## 0.1.866 -- NEGATIVE: submit admission fixed; unscoped firmware timeout bypasses recovery

- Date: 2026-08-25.
- Changes tested: parse Honeykrisp's legal barrier-first compute stream before
  validating its executable launch, and preflight the complete persistent
  queue heap reservation before mutating either heap. The 32-slot Honeykrisp
  staging ring remains enabled.
- Admission result: the former stage-1003 compute rejection and queue-create
  step-8 partial reservation did not recur. The desktop completed 944 GPU
  submissions and 775/775 presents and scanouts before the terminal event.
- Stability result: **hardware-negative.** Firmware emitted a TIMEOUT with
  `stamp_index=-1`. KMD classified the absent exact slot as a timeout-probe
  mismatch, skipped its halt/resume recovery path (`attempts=0`), faulted two
  live queues at fence 976, and reported adapter-reset-required page faults to
  dxgkrnl. DWM then lost the GPU device; its next submit failed at stage 7 with
  `STATUS_DEVICE_HARDWARE_ERROR` and the panel remained black. DCP and scanout
  had no failure, so the visible blackout was downstream of the unrecovered GPU
  timeout rather than a display-controller fault.
- Asahi comparison: Asahi treats a negative event slot only as an unknown
  culprit. It still records pending work and unconditionally runs firmware
  recovery. The next iteration must preserve the exact-slot grace path while
  ensuring an unscoped timeout cannot bypass halt/resume recovery.
- Evidence: `build/gputriage/866-blackout/probe.txt` and
  `build/gputriage/logs-20260825-155112-build/gputriage/866-blackout/logs/`.

## 0.1.867 -- NEGATIVE: 0x119 is gone, but BG executable rejection remains

- Date: 2026-08-25.
- Exact prior failure: the 0.1.866 crash was
  `VIDEO_SCHEDULER_INTERNAL_ERROR (0x119)`, parameter 1 `2`, parameter 2
  `STATUS_DEVICE_REMOVED`. A concurrent submit was interrupted in the direct-
  binding hash loop, but that loop was not the fault. TDR had closed the submit
  drain gate and `DxgkDdiSubmitCommandVirtual` returned
  `STATUS_DEVICE_REMOVED`, which is outside that DDI's allowed return set.
- Change: a negative-slot firmware timeout now requests one bounded
  halt/recovery pass before its terminal queue outcome, matching Asahi's
  unknown-culprit ordering. A virtual submit racing a closed TDR/stop gate now
  takes the DDI's ordered `STATUS_INVALID_PARAMETER` rejection path instead of
  returning the forbidden device-removed status. The complete callback closure
  is now `{STATUS_SUCCESS, STATUS_INVALID_PARAMETER}`.
- Hardware result: the exact 600-frame flip triangle completed at **146.45
  fps** with 744 KMD submissions. A following 20-second, 60-Hz GDI compositor
  repaint completed with 787 additional submissions and 763 exact presents.
  DWM and Explorer remained responsive; no `0x119`, TDR event, firmware fault,
  poison, kick timeout, or scanout mismatch occurred.
- Correctness result: **hardware-negative.** Between the triangle bracket and
  the compositor pre-capture, one Explorer-owned render submit failed at entry
  1144, stage 1104, with `STATUS_INVALID_IMAGE_FORMAT`. Stage 1104 is the BG
  meta-shader's all-zero executable guard. Later submissions and presentation
  continued, so this is not the former fatal TDR race, but a rejected legal
  desktop submit still disqualifies the build. Preserve the fail-closed guard
  and attribute why executable publication/readback was stale or incomplete.
- Recovery qualification remains open: neither bounded workload produced a
  firmware timeout, so the new negative-slot halt/recovery branch itself was
  not exercised on hardware. Do not call the timeout problem fully solved from
  this run alone.
- Performance is still unacceptable. The triangle measured about **0.914
  ms/submit** of KMD CPU and generated 3,813 scheduler-DPC requests for 744
  submissions. The compositor window measured about **2.509 ms/submit**,
  14,395 DPC requests for 787 submissions, and **3.06 GB** of read-
  synchronization traffic. Stability improved; the remaining synchronization,
  shadow, and work-admission costs remain active work.
- Evidence: `build/gputriage/repro-867/` and
  `build/gputriage/logs-20260825-172535-867-stage1104/`.

## 0.1.868 -- NEGATIVE: live-zero BG executable boundary isolated

- Date: 2026-08-25.
- Package state: sole display package `oem56.inf`, version `0.1.868.0`;
  signed KMD SHA-256
  `5D0BE0BC3B7AF271E56BBC7D0009F7FBDB35AE9336074C4578BBA4A0C452B27A`.
  The 0.1.867 Triton, DXVK, Honeykrisp, and ICD-manifest bytes remained pinned.
- Change: retain the stage-1104 all-zero rejection and add a failure-only v141
  discriminator. It records the exact pipeline and code VA/UAT backing,
  direct-or-shadow owner, complete-clean-set coverage and generations, then
  performs one exact publication and reread with byte fingerprints. Healthy
  submits do no additional work.
- Startup result: the driver reached `CM_PROB_NONE`; DWM and Explorer were
  responsive, source visibility ended on, and the clean baseline completed
  373/373 GPU submissions plus 338/338 scanouts with zero failure, TDR, poison,
  firmware-down event, or kick failure.
- Matched performance result: the 600-frame windowed flip bracket completed in
  4.651 seconds and reported 129.00 harness fps. Its 739 additional submits
  consumed **0.720 ms KMD CPU/submit**. Backing retention cost 0.385 ms/real
  submit, final synchronization 0.145 ms, materialization 0.064 ms,
  publication 0.043 ms, lock wait 0.053 ms, and preflight 0.024 ms. The bracket
  copied 90.67 MB into allocation shadows and generated 3,940 scheduler-DPC
  requests. The application measured 2.925 ms per `Present`; the scheduled-task
  wall clock includes launch/poll overhead and is not a panel-rate claim.
- Correctness result: **hardware-negative.** Immediately after the matched
  bracket, an Explorer-owned submit failed at entry 1140, stage 1104, with
  `STATUS_INVALID_IMAGE_FORMAT`. The v141 discriminator classified boundary 8:
  pipeline `0x11ffb80000` was covered by the complete v5 clean set, but direct
  WC code VA `0x11ffc10180` was not. Its live backing was physical
  `0x103c7b80180`, exact publication succeeded, and the post-publication read
  still contained zero nonzero words with FNV-1a `a7b537c5`. UAT walks,
  ownership, publication, and readback all succeeded.
- Verdict: the failure is not a stuck GPU or a KMD shadow/direct-publication
  omission. It is now bounded to Honeykrisp producing an all-zero executable
  or publishing a valid-looking plan that names the wrong live zero address.
  Match the exact code VA against opt-in BG/EOT producer fingerprints before
  changing synchronization. The prior 0.1.867 light-use hang is the downstream
  effect: two identical rejections produced repeated `D3DERR_DEVICELOST`, left
  VidPN source visibility off, and froze the panel despite later successful GPU
  work, zero outstanding fences, and no TDR/fault/poison.
- Evidence: `build/gputriage/repro-868/` and
  `build/gputriage/logs-20260825-174623-867-minimal-use-stage1104-hang/`.

## 0.1.869 -- NEGATIVE: render producer is valid; compute validation rejects Explorer

- Date: 2026-08-25.
- Package state: sole display package `oem41.inf`, version `0.1.869.0`;
  signed KMD SHA-256
  `64B9F01358BC60D07E8297504D6FD3397D6D7A9B7FDE8D01F821AB82F379FD00`.
  The 0.1.868 KMD source, Triton, DXVK, and ICD-manifest bytes stayed pinned.
  The sole functional change was an opt-in Honeykrisp BG/EOT producer
  fingerprint build, signed SHA-256
  `D766F1265455D722925424A94AF9BF0A9A734AE284FB009C4DEB0E285C73409D`.
- Producer result: an isolated 60-frame process with the logging switch in its
  exact interactive environment compiled three dynamic BG/EOT programs. All
  three had `main_offset=0`; compiler source and executable-pool mappings were
  nonzero and byte-identical. Their source/mapped main FNV pairs were
  `3d912f7a`, `f3802a52`, and `7c40b0bd`. This proves the normal single-threaded
  compiler/upload path and also proves that Aurora's `+ main_offset` change is
  a no-op for these programs. The dedicated file sink created an empty file
  because its append-only handle could not acquire the byte-range lock; stderr
  preserved the complete records, and the sink fix is built but was not part
  of this hardware iteration.
- Matched performance result: the 600-frame triangle added 738 KMD submits in
  4.862 seconds. It reported 123.41 app fps and 2.636 ms per `Present`, while
  only 109 physical presents completed, or 22.42/s. KMD CPU was **0.951
  ms/submit**: backing retention 0.513 ms/full submit, final synchronization
  0.195 ms, materialization 0.080 ms, lock wait 0.069 ms, publication 0.055 ms,
  and preflight 0.033 ms. Retained-plan work was 0.163 ms/full submit. The
  bracket copied 109.11 MiB into allocation shadows, 151.4 KiB/submit, and
  generated 3,872 scheduler DPCs. No submission, TDR, firmware, kick, or
  scanout failure occurred inside the bracket.
- Stability result: **hardware-negative.** Immediately after a fresh Explorer
  exercise, the panel blacked out. KMD recorded two Explorer-owned submit
  rejections, first at entry 1154, stage 1003, with
  `STATUS_INVALID_IMAGE_FORMAT`; four `D3DERR_DEVICELOST` reports followed.
  This is the compute-executable validation pass, not the stage-1104 render
  path instrumented by 0.1.868. At capture the GPU had completed 4,055
  submissions, had zero outstanding fences, and showed zero TDR, firmware,
  kick, poison, or scanout failure. Source visibility cycled off and back on.
  The blackout was therefore the downstream DWM/DXGI response to the rejected
  compute submits, not a wedged GPU or DCP.
- Next gate: retain every fail-closed guard and add a failure-only discriminator
  to every stage-1003 exit before changing synchronization. Separately, source
  review proved that Honeykrisp's shared BG/EOT hash table, ralloc parent, and
  shader pool are used concurrently without the existing cache lock under
  legal parallel command-buffer recording; a serialized cache fix is prepared
  as a distinct later hardware change.
- Evidence: `build/gputriage/repro-869/`,
  `build/gputriage/repro-869/triangle-bg-eot.stderr`,
  `build/gputriage/repro-869/blackout-probe.txt`, and
  `build/gputriage/logs-20260825-181623/`.

## 0.1.870 -- NEGATIVE: cache serialization is correct but stage 1003 persists

- Date: 2026-08-25.
- Package state: sole display package `oem56.inf`, version `0.1.870.0`;
  signed KMD SHA-256
  `BA0FDE78D0901BBBEDDF407FDA9ED82A200978747BEDB7214F610DEF42DD4817`.
  The KMD, Triton, DXVK, and ICD-manifest bytes stayed pinned. The sole normal-
  runtime change was Honeykrisp commit `a52fe689421cfa521ce41338198adff02ba4bad9`:
  hold the existing shader-cache lock across dynamic BG/EOT lookup, complete
  miss compilation, shared-pool upload, and insertion. The signed Vulkan DLL
  SHA-256 was
  `E67997C4D9513AC610C91306CD787A08EB9241B419887F3B8602B47357AC8906`.
- Source result: the change closes real unsynchronized mutations of the shared
  hash table, ralloc ownership tree, and transient shader-upload pool, sharing
  exclusion with the existing precompiled-helper path. Full Mesa host,
  sanitizer, ABI, scanout, and strict ARM64 package gates passed.
- Hardware result: **negative before workload.** The clean GPU-on boot reached
  `CM_PROB_NONE` with the exact package and System32 UMD hashes, DWM and Explorer
  live, and no logging switch enabled. Before the first benchmark, diagnostics
  already recorded one submit rejection at entry 344, stage 1003, with
  `STATUS_INVALID_IMAGE_FORMAT`. During light interactive use the user then
  reported obvious intermittent hitches; the count first rose to ten stage-1003
  rejections and one stage-1104 all-zero render-executable rejection. A desktop
  selection drag then raised stage 1003 to fourteen and blacked out the panel
  with source visibility left off. The GPU had completed 2,969 jobs, held zero
  outstanding fences, and reported no TDR, firmware-down event, poison, kick
  failure, or scanout corruption; 1,491 of 1,492 scanouts had completed before
  DWM hid the source. Cache serialization therefore remains a source-correct
  fix but does not solve the intermittent executable-validation failure class.
- Next gate: do not weaken the rejection and do not reapply the barrier-first
  parser already present since 0.1.866. Split every stage-1003 exit with a
  failure-only discriminator covering CDM shape/read, pipeline pointer/read,
  code offset/read, and all-zero code. A separate source audit found that v5
  global dirty-range detachment can publish a command buffer while another
  thread is still recording it; correlate the exact failing boundary before
  changing that protocol.
- Evidence: `build/gputriage/repro-870/baseline-probe.txt`,
  `build/gputriage/repro-870/after-user-hitches-probe.txt`, and
  `build/gputriage/repro-870/after-desktop-drag-failure-probe.txt`.

## 0.1.871 -- NEGATIVE: render rejection reproduced, scheduler bugchecked

- Date: 2026-08-25.
- Trigger: both 0.1.869 and the separately tested 0.1.870 Honeykrisp cache-lock
  package rejected Explorer compute submits at stage 1003 with
  `STATUS_INVALID_IMAGE_FORMAT`. The 0.1.869 blackout capture had two such
  failures, first at entry 1154, while the GPU completed 4,055 submissions,
  held zero outstanding fences, and reported no TDR, firmware, kick, poison,
  or scanout failure. Its recorded `plan_va` was the stale value left by the
  preceding plan walk and did not name the failing indirect compute range.
- Diagnostic contract: append-only paging diagnostics v142 splits every
  fail-closed stage-1003 condition into 14 stable boundaries spanning the CDM
  head/launch, pipeline offset/synchronization/read, and code
  offset/synchronization/read/all-zero guard. The sticky first record includes
  the command index, CDM cursor/end and words, exact pipeline/code VAs and
  bytes, original and diagnostic-reread copy results, UAT backing, shadow or
  direct ownership/cache class, full clean-proof coverage, and mapping,
  direct-binding, PFN-conflict, and shadow generations. The DDI failure VA now
  names the exact failing CDM, pipeline, or code range.
- Publication discriminator: only the existing all-zero-code boundary forces
  one exact `PUBLISH` call with no clean-set shortcut and then rereads the same
  64 code bytes. The submit-scoped WC batch has already been finished and
  detached at this point, so this call creates and finishes a local run before
  the post-copy. Every other boundary is observational, and every original
  rejection status and all-zero guard remains unchanged.
- Build result: the full host suite passed 521 contract checks plus all driver
  suites, then repeated cleanly under ASan/UBSan. The strict Windows ARM64
  `/O2 /W4 /WX` build, packed-store codegen checks, queue/TDR stack checks, and
  final linked-kernel stack gate passed with a 0x900 maximum frame and 0x1bb0
  maximum direct chain. The standalone ARM64 memory probe also built with the
  v142 decoder. The signed KMD SHA-256 was
  `A846C9A8A7609CF837874715340C487F67FF9941436289F6AD88C03ED0C15792`;
  the 0.1.870 cache-locked Honeykrisp and pinned Triton/DXVK bytes remained.
- Hardware result: **negative.** The clean GPU-on baseline matched v142 and
  completed 403 kicks plus 366/366 scanouts with zero submit failure. The first
  bounded desktop-drag pass then reproduced one Explorer-owned stage-1104
  rejection at entry 502. The existing render discriminator again recorded
  boundary 8: direct-WC code VA `0x11ffc10180` remained all-zero after a
  successful exact publication and reread. Source visibility stayed on and
  later submissions completed.
- Crash result: a following bounded Start/Search/Control-Center exercise caused
  a system bugcheck before the stage-1003 sticky record could be read. The
  exact event is `VIDEO_SCHEDULER_INTERNAL_ERROR (0x119)`, subtype 2, returned
  status `STATUS_INVALID_PARAMETER (0xc000000d)`. Hypervisor state showed CPU 0
  in `watchdog.sys -> KeBugCheckEx -> xHalHaltSystem` with every peer frozen by
  the bugcheck rendezvous, not an AIC/IPI stall. CPU 4 was merely interrupted
  in `agxw_pte_group_coalesce+0xf4`; this is not a faulting stack. The matching
  minidump SHA-256 is
  `BEBD6EAEC4B67FA125D5F7BEE96E14E247F557F31185068EEAC3D5438D238880`.
- Verdict: v142 preserves the exact future compute discriminator, but this run
  did not capture a live stage-1003 record before dxgkrnl converted a rejected
  submit into 0x119. Separately, source audit proves the v5 dirty protocol can
  detach a command uploader while another thread is still recording it. The
  next single behavioral change is an exact end-of-record dirty mark for only
  each main/USC command BO's used interval; preserve the cache lock, v142, and
  all fail-closed guards.
- Evidence: `build/gputriage/repro-871/baseline-probe.txt`,
  `build/gputriage/repro-871/after-desktop-drag-probe.txt`,
  `build/gputriage/repro-871/after-desktop-drag2-probe.txt`,
  `build/gputriage/repro-871/after-shell-stress-hv-state.txt`,
  `build/gputriage/repro-871/post-crash-events.txt`, and
  `build/gputriage/repro-871/082526-19375-01.dmp`.

## 0.1.872 -- PARTIAL: command uploads stay valid; backing teardown still faults

- Date: 2026-08-25.
- Package state: sole Aurora display package `oem60.inf`, version
  `0.1.872.0`; signed KMD SHA-256
  `0BA243DB6A38ECC37EEF9EAA4C0F0FF313CCD489A96C29DF7470908B6043D112`.
  The KMD behavior, v142 discriminator, Triton, DXVK, ICD manifest, and BG/EOT
  cache lock stayed pinned. The only render change was Honeykrisp commit
  `9f3c6bbf318cdfcc0a8ae43071b377d7ddb84089`: every reusable main and USC
  command-upload BO now tracks its exact used high-water and republishes
  `[0, used)` after stream merge and every terminator write. The signed Vulkan
  DLL SHA-256 was
  `022D06B4D803F066A24E9F60A39D17B5756B84C1484594A3B3F5BD6DC5B05EBE`.
- Command-publication result: **provisionally positive.** The clean baseline
  completed 366 submits with no rejection. A bounded 24-pass desktop selection
  drag then completed and the following shell/flyout exercise raised the total
  to 1,404 KMD submissions. Neither stage 1003 nor stage 1104 occurred. All
  1,404 kicks succeeded, all 747 scanouts completed exactly, source visibility
  remained on, the fence census drained to zero, and there was no firmware,
  poison, or kick failure. This closes the observed command-uploader race for
  this gate, but it does not cover dynamic BG/EOT programs in the separate
  device-global executable pool.
- Package stability result: **negative.** The drag produced one submit rejection
  at stage 15, `AgxwQueueSubmitBackingPrepareLocked`, with
  `STATUS_DEVICE_CONFIGURATION_ERROR`; shell/flyout activity raised that count
  to two. Later submissions still succeeded. Restarting Explorer for the shell
  trigger then exposed a firmware event timeout. The driver reported
  `TRANSPORT` and `RESET` DMA faults without an engine-status query, and queue
  teardown amplified recovery by recording 88 stage-64 `STATUS_IO_TIMEOUT`
  failures while holding the lock needed by timeout recovery. DWM, Explorer,
  SearchHost, and StartMenuExperienceHost remained responsive after the bounded
  test, but the shell task stopped at cycle eight. The upstream timeout, the
  teardown lock inversion, and backing-prepare rejections block a stable
  verdict.
- Next gates: preserve the exact end-of-record command publication. Test the
  separate exact use-time republish for referenced immutable BG/EOT programs.
  In parallel, split stage-15 backing preparation into named boundaries and
  stop normal context/process teardown from reporting DMA faults for already
  drained work.
- Evidence: `build/gputriage/repro-872/after-desktop-drag-probe.txt` and
  `build/gputriage/repro-872/after-shell-flyout-probe.txt`.

## 0.1.873 -- POSITIVE GATE: referenced BG/EOT programs stay published

- Date: 2026-08-25.
- Package state: sole Aurora display package `oem57.inf`, version
  `0.1.873.0`; signed KMD SHA-256
  `8F8C0BED5AEC6D672032F444752339083B4779FAC17A656DFDEA7DD67931A1C2`.
  The KMD behavior and all pinned render components except Honeykrisp stayed
  unchanged. Honeykrisp commits `9f3c6bbf318cdfcc0a8ae43071b377d7ddb84089`
  and `c536934511d6b39ee729a1007792f441d7556771` retain exact end-of-record
  command-uploader publication and add exact end-of-record publication for
  each immutable dynamic BG/EOT program referenced by the command buffer. No
  global executable-pool scan or whole-BO publication was added. The signed
  Vulkan DLL SHA-256 was
  `27241B66E95000010DAEBD3628AACFB335A680226D91411B9F0EFA68E145E946`.
- Hardware result: **positive for the isolated publication gate.** The exact
  clean boot reached `CM_PROB_NONE` with 420 submits and 389/389 scanouts. A
  bounded 24-pass desktop selection drag completed and raised the totals to 554
  KMD submit calls, 552 successful GPU kicks, and 502/502 exact scanouts. Stage
  1003, stage 1104, all submit-DDI failures, DMA faults, TDR recovery, firmware
  failure, kick failure, and the outstanding-fence census all remained zero.
- Scope: this proves the targeted global BG/EOT use-time publication under the
  known blackout trigger. It is not a full driver-stability claim. The KMD is
  unchanged from 0.1.872, so the known Explorer-restart firmware event timeout,
  teardown/recovery lock inversion, and fixed-node backing-capacity failure
  remain separate gates.
- Evidence: `build/gputriage/repro-873/baseline-probe.txt` and
  `build/gputriage/repro-873/after-desktop-drag-probe.txt`.

## 0.1.874 -- NEGATIVE: teardown lock inversion removed; source stays hidden

- Date: 2026-08-25.
- Package state: sole ranked package `oem60.inf`, version `0.1.874.0`;
  signed KMD SHA-256
  `070B0758B299371A4D351DE19ACB0C051D02714B21E09B9A2E27AE3C82D2A7E2`.
  The pinned 0.1.873 render bundle was byte-identical, including Honeykrisp
  SHA-256
  `27241B66E95000010DAEBD3628AACFB335A680226D91411B9F0EFA68E145E946`.
- Change: context teardown no longer holds `DeviceLock` while polling the exact
  retained DestroyContext DeviceControl transaction. Each observation takes
  the lock, snapshots the transaction, releases the lock, permits timeout
  recovery to run, and retries after 1 ms within Asahi's one-second budget.
  This removes the 0.1.872 lock inversion without resending or abandoning the
  transaction.
- Hardware result: **negative for full stability.** The cold boot reached the
  desktop and accepted 875 submit DDIs. All 846 GPU kicks completed; 690/690
  flip presents completed; the outstanding-fence census was empty. There was
  no submit failure, TDR, GPU fault, poison, firmware-down transition, paging
  failure, kick timeout, or kick failure. DWM and Explorer remained alive.
  The panel nevertheless blacked out because source visibility advanced to
  `on=5, off=5, last=0` and was never restored. This is a display/source-
  lifecycle failure, not an execution hang.
- Teardown result: two of five QueueDestroy entries observed transient stage-64
  `STATUS_RETRY` (`0xC000022D`), while all 15 context, seven device, and three
  process teardowns completed. The former 88-entry `STATUS_IO_TIMEOUT` storm did
  not recur, but this boot did not produce the upstream firmware TIMEOUT needed
  to exercise recovery through the corrected lock boundary. Keep the fix; do
  not claim its timeout-recovery gate complete yet.
- Fresh cost attribution across 846 completed submissions: backing/retention
  averaged 1.799 ms/submit, including 1.097 ms read retention and 0.362 ms write
  retention. Final synchronization averaged 0.574 ms, including 0.508 ms of
  retained-plan validation. Materialization averaged 0.180 ms while clearing
  3.89 MiB of VM storage per submit; publication averaged 0.119 ms. Completion
  processing entered `DeviceLock` 11,358 times, or 13.43 entries per submit.
- Evidence: `build/gputriage/874-blackout/live-probe.txt` and
  `build/gputriage/874-blackout/process-events-shutdown.txt`.
