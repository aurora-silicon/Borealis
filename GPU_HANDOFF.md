# GPU handoff - AppleAgxWddm, as of 0.1.833.0 (2026-08-24)

Target: J414s (M2 Pro MacBook Pro), profile `internal-storage`, driver
`AppleAgxWddm` on `ACPI\NTAS0024`. Unified GPU + display miniport, WDDM 2.1.

Everything below is measured on hardware unless it says otherwise. Tick values
are the ARM generic timer at **24 MHz**, so 1 tick = 41.67 ns. Every number in
this file has been converted for you.

### Current operator state: 0.1.833 combines interval certificates and exact clearing

0.1.833.0 is the sole-ranked GPU package and ran at `CM_PROB_NONE` with the
exact live PE identity `SizeOfImage=0x10d000, CheckSum=0x10feb5`. The same boot
loaded AIC HAL 1.0.0.11 with `SizeOfImage=0x74000, CheckSum=0x13db5` and SHA-256
`b99051672fe3597d69c359f63ed24bc56491bf8133d9bb72753e92de01670bd9`.

The version replaces exact-key read-range certificates with sorted, merged
interval certificates. A certified containing interval now proves a smaller
page-aligned request without another census. It also stops blanket-clearing
complete CPU-authored AGX records before their serializers immediately zero
and rewrite them; only firmware/GPU incremental-output objects retain the
Asahi `array_empty` zero baseline.

The live 50-second bracket completed 1,732 SubmitCommand calls, 1,710
synchronized submissions and 1,195 exact presents/completions. There were zero
TDR attempts, GPU faults, poison sites, submit failures, kick timeouts,
firmware-down events, uncertain scanouts or abandoned presents. The second
30-second window warmed the interval certificate to 5,316 hits across 10,981
lookups (48.41%), covering 15,716 requested pages. Global materialization
cleared only 93,516 bytes across 1,064 synchronized submits, or 87.89 bytes per
submit. These optimizations remain enabled.

The bracket was not workload-matched: the user interactively increased GPU
load during the second half. The first 20-second interval averaged 3.173 ms per
SubmitCommand and 1.982 ms per final synchronization. Its final-sync split was
1.341 ms declared-source work, 0.475 ms redundant plan validation and 0.130 ms
direct publication. The next 0.1.834 iteration combines the prepared immutable
single-pass final-sync publication plan with bulk submit-owner retention, then
remeasures these phases together. Evidence is under
`build/gputriage/833-hardware/` in the hardware worktree.

### Current operator state: 0.1.828 removes repeated UAT table scans

0.1.828.0 is the sole-ranked GPU `oem80.inf` and booted at `CM_PROB_NONE` on
native fixed 120 Hz. It retains 0.1.827's per-page WC topology certificate and
adds an exact caller-owned alias from a translated physical leaf address to
the current tracked UAT table. Every alias hit revalidates the live table,
exact 16-KiB physical address, CPU cookie, and span; collision, stale entry,
teardown, or mismatch falls back to the former bounded scan. This removes the
repeated linear search through as many as 256 tracked tables without changing
the frozen mapper ABI or translation authority.

The controlled 20-second Steam bracket completed 251 real GPU submissions and
228 exact presents. Total SubmitCommand CPU averaged 1.708 ms/call and final
synchronization 0.828 ms/submit while processing 2,221.6 direct pages per
submit. Declared synchronization was 0.157 ms, plan validation 0.626 ms,
backing retention 0.569 ms, materialization 0.175 ms, and publication
0.115 ms. The WC topology certificate replayed 523,256 of 557,634 candidate
pages (93.84%) and the read-retention snapshot hit 239 of 251 lookups. All 251
kicks completed; submit failures, TDR, fault, firmware-down, poison, kick
failure, display mismatch, outstanding fences, broadcast publication, and WC
certificate publication failure remained zero. The later captured cumulative
record remained clean through 557 completed kicks and 516 exact presents.

This is a positive directional result, not a matched percentage against
0.1.827: the new bracket carried 69.5% more direct pages per submit than that
version's cumulative record. Despite that, total submit time fell from
1.875 ms to 1.708 ms, declared synchronization from 0.268 ms to 0.157 ms, and
backing retention from 0.736 ms to 0.569 ms. The optimization is retained as
the default. Evidence is under `build/gputriage/828/`.

The largest measured submit cost is now the redundant KMD v5 plan pass at
0.626 ms/submit. Convert Honeykrisp's complete, generation-qualified clean set
to validation-only reuse before spending effort on smaller publication
bookkeeping. Materialization also clears 1,240,720,768 bytes of VM structure
storage in this 251-submit bracket (4.71 MiB/submit), and scheduler admission
still generated 5,648 DPC generations (22.5/submit). The independent exact
`0xC8 IRQL_UNEXPECTED_VALUE` investigation remains open; it is not attributed
to unfinished GPU work.

### 0.1.826: Fast-IPI wake serialization fixed

0.1.826.0 is the sole ranked GPU `oem80.inf`; AIC HAL `oem354.inf`, version
`1.0.0.7` dated 2026-08-23, is the sole ranked interrupt-controller package.
The GPU is at `CM_PROB_NONE` on native fixed 120 Hz. The installed HAL DLL
SHA-256 is
`D2C84552AF43CEDA2C2021CAD99B605F9F5AF8CD5B0C1F573CD0F6AA8F87668B`,
which exactly matches the locally built accept-time transport candidate.

The 0.1.825 cursor/load stop was `0x1DB`, not a GPU TDR. The one-deep m1n1
Fast-IPI transport retained an old generation until Windows controller EOI;
that suppressed a newer deliverable IPI. The 250 ms retry replayed only the old
token, leaving less than 50 ms before Windows' exact 300 ms watchdog. 0.1.826
publishes the exact Windows active token, executes a barrier, and commits the
m1n1 transport wake in Accept before returning the line. Windows token
ownership remains live until exact EOI. This matches Asahi's physical-latch
acknowledgement before its software IPI mux and permits a higher-priority IPI
to arrive while an older Windows token is active.

The exact former trigger passed. With Steam loaded, the hardware-cursor task
executed at least 5,641 moves over 71.6 seconds before deliberate termination
inside the two-minute test ceiling. SSH, DWM, Explorer, Steam, and the devnode
remained responsive. The final record contained 2,115 completed GPU kicks and
2,069 presents/exact scanout completions, with zero `0x1DB`, `0x101`, TDR,
fault, poison, kick failure, display mismatch, or outstanding fence.

The measured 30-second stress interval averaged 2.556 ms per SubmitCommand and
1.749 ms per final synchronization across 3,594.0 direct pages per real
submit. This is not a submit optimization iteration. The whole-vector WC
certificate still produced only four hits and 1,028 hit pages across 334
lookups. Continue with per-range certification; then hardware-test the refined
single-flight scheduler-DPC gate independently.

Evidence is under `build/gputriage/826/`.

### 0.1.825: exact-vector certificate had zero live hits

0.1.825.0 was tested as sole-ranked `oem352.inf` at `CM_PROB_NONE` on the native
fixed-120 path. Its diagnostics contract is v135/13112. The version adds an
eight-way persistent WC census certificate keyed by an entire exact v5 clean
vector and all relevant VM/UAT/process/binding/cache-conflict epochs. Every hit
would retain the required local ordering barrier; WB, mixed, shadow, unmapped,
overflow, and stale cases stay exact.

The implementation is correct but the hardware result is negative. In a
steady 343-submit Steam interval, every logical read vector changed, all 343
lookups missed by exact range vector, all 343 misses published a replacement,
and certificate hits and hit pages were both zero. The vector averaged 8.42
ranges. Final synchronization therefore still classified 4,368.1 direct pages
per submit and averaged 3.346 ms. Total SubmitCommand CPU was 4.265 ms,
declared synchronization 2.780 ms, backing retention 0.565 ms,
materialization 0.125 ms, and publication 0.177 ms. Only one WB page was
cleaned per submit. This heavier bracket is not a frame-matched regression
claim; it proves that whole-vector persistence has no yield. Replace it with
per-range certificates so stable WC allocations can hit while transient
command ranges remain exact.

Before the platform stop, all 343 kicks and presents completed exactly, with
zero TDR, GPU fault, poison, kick failure, display mismatch, or broadcast WC
publication. The loaded-Steam 6,000-move cursor gate then ended in bugcheck
`0x1DB IPI_WATCHDOG_TIMEOUT`, not a GPU TDR. CPU 1 entered `KeBugCheck2`; all
peers froze in `KiCheckStall` through `KiIpiProcessRequests`. The separately
root-caused mechanism is a one-deep Fast-IPI transport priority inversion: an
old active Windows token can suppress a newer deliverable wake until Windows'
exact 300 ms watchdog expires. The prepared Asahi-style fix commits transport
wake ownership at interrupt acceptance while retaining exact Windows token
ownership until EOI. Hardware-gate that transport fix before the next loaded
cursor performance test.

0.1.824 remains the matched performance reference. Its 456-submit Steam
interval averaged 2.518 ms/call and 0.625 ms/final synchronization; WB cleaning
was 0.0110 ms across 15.24 pages per submit. Its subsequent 6,001-move cursor
interval exposed the target: 4,270 direct pages and 2.400 ms final sync per
submit, plus 20.24 scheduler-DPC generations and 2.95 empty completion drains
per submit.

Evidence is under `build/gputriage/825/` and `build/gputriage/824/`.

### 0.1.823: O(1) miss publication, hardware gate blocked by platform timer

0.1.823.0 is the sole ranked `oem352.inf`. A VA-cache miss now carries a
DeviceLock-epoch-stamped empty-slot reservation through the exact UAT walk, so
successful publication is one validated store instead of a second hash/probe
chain. The first live record proves the path: 1,076,218 misses, 791,939
publishes, and zero publication probes or publication-probe exhaustions. All
submit/TDR/fault/poison and broadcast-WC counters were zero.

The 6,000-move Steam gate did not complete. It ended in bugcheck `0x101`, Arg1
`0x14`, Arg4 `1`: CPU 1 stopped receiving clock interrupts and the other CPUs
froze in `KiCheckStall`. This repeats the independent m1n1 timer-reflector
failure previously captured on CPU 8. Preserve 0.1.823, fix the sub-watchdog
timer rescue, and only then rerun the bracket. Evidence is under
`build/gputriage/823/` and `build/gputriage/823-hang/`.

The next dominant submit fix is outside the KMD: pinned DXVK forces ordinary
Honeykrisp tiler allocations to `HOST_CACHED`, overriding Honeykrisp's WC-first
memory ordering. The prepared fix retains tiler render behavior but leaves
ordinary host-visible coherent pools WC; explicit `HOST_CACHED` remains WB.
That directly targets the measured 2,267 WB pages (35.4 MiB) and 1.122 ms of
cleaning per submit.

### 0.1.822: stable VA-cache baseline

0.1.822.0 is the sole ranked `oem353.inf`. It replaces the saturated physical
shadow-owner cache with an 8,192-entry, 16-probe GPU-VA cache whose lifetime is
one uninterrupted `DeviceLock` hold. Entries are qualified by the exact UAT
identity, mapping generation, TTBAT, VM slot, and 16-KiB VA. They retain the raw
leaf and optionally a proven direct WB/WC class; every consumer still applies
its own permissions and unmapped-page policy. A lock drop ends the epoch.

The 89-second Steam plus 6,000-move hardware bracket completed 2,134 real
submissions, 2,099 presents, and 2,099 exact scanout completions. All kicks
completed. Local WC publication advanced 4,272 times and broadcast publication
remained zero. DWM, Explorer, Steam, SSH, and the devnode remained responsive.
There were zero submit failures, TDR attempts, GPU faults, poison sites,
stale/conflicting bindings, kick failures, DCP overlaps, token errors, or
display-reset events.

The performance result is positive but smaller than required. Total submit CPU
fell from the 0.1.821 reference's 3.122 to 3.106 ms. This bracket did 15.5% more
direct-page work per submit, so final sync rose from 2.327 to 2.429 ms; normalized
final cost fell from 1.175 to 1.062 us per candidate. The measured present rate
rose from 16.9 to 23.5/s, although the brackets are not frame-exact. Backing
retention fell from 0.508 to 0.427 ms, plan validation from 0.435 to 0.406 ms,
direct publication from 0.169 to 0.128 ms, and materialization from 0.136 to
0.099 ms. Declared synchronization was 1.879 ms and WB cleaning 1.122 ms across
2,267 WB pages per submit.

The cache itself hit only 6.59% of translation requests and 0.82% of class
requests. Each miss currently probes once for lookup and then walks the same
chain again to publish, totaling 17.18 million lookup probes plus 16.02 million
publication probes in this bracket. The immediate next fix is to return the
empty slot as a stamped insertion token so a successful exact walk publishes in
O(1). Keep bounded fallback, the 70% load cap, and the exact lock lifetime.

Evidence is `build/gputriage/822-before.txt`,
`build/gputriage/822-after.txt`, and `build/gputriage/822-delta.txt`.
The packaged KMD SHA-256 is
`533DF5A2F135E912AEAF7BD662DAD14AC95B742EFFC9EA2F894936F2CC891482`;
the packaged Honeykrisp SHA-256 is
`9F77CC36DCCEFD214890D57759BF5FE3F1C089CF7AC583E699A1BBABC6605B21`.

### 0.1.820: WC-first works, but command staging restored one IPI

0.1.820.0 is the sole ranked `oem351.inf`. It makes ordinary Windows Vulkan
memory write-combined by default, keeps explicit `HOST_CACHED` and shared or
external executable memory write-back, and makes private command staging WC.
The first live 24-submit delta confirms the policy is active: direct WB pages
fell to 1,099.5 per submit, declared synchronization to 0.974 ms, final
synchronization to 1.291 ms, and total SubmitCommand CPU time to 2.975 ms.
This is a short compositor sample, not the final Steam A/B, but the cache-class
direction is decisive.

Do not stress 0.1.820. It also exposed an exact contract gap: each submit
incremented both WC publication counters once. The early command-buffer gather
runs before KMD attaches the validated v5 producer-release proof, so the new WC
staging BO takes the legacy all-processor path; the later complete v5 sync uses
the correct local path. Preserve WC-first, but extend the existing v5 proof to
that exact early command-buffer publication in 0.1.821. Legacy, foreign, and
non-submit synchronization must keep the conservative fallback.

Evidence is `build/gputriage/820-before.txt`,
`build/gputriage/820-idle2.txt`, and `build/gputriage/820-idle-delta.txt`.
The packaged KMD SHA-256 is
`B8222E8B58FD0077890424A1CA9E21F6D51C010B446B8668A89D11A98395463B`;
the packaged Honeykrisp SHA-256 is
`621B4365E6D68CC2FA297C253B6B1B6253DDE570F044329E2E19D60E69FD99A2`.

### 0.1.819: negotiated submit publication removed broadcast IPIs

0.1.819.0 is the sole ranked `oem352.inf`. Honeykrisp v5 now completes its
producer work, executes an ARM64 system memory barrier, and sets the negotiated
`HOST_WRITES_RELEASED` proof immediately before `D3DKMTSubmitCommand`. KMD
accepts that proof only with validated v5 complete read and clean sets. Proven
submissions use one local write-buffer drain and memory barrier. Legacy,
foreign, and unproven submissions keep the all-processor compatibility path.

The fast path is active on hardware. In the last clean Steam/cursor record,
1,562 WC submissions used local publication and zero used the broadcast
fallback. This removes the 0.1.818 workload's 2,346 per-submit all-processor
rendezvous and roughly 21,114 remote Fast-IPI deliveries. Keep the negotiated
path enabled by default.

Performance improved but is not close to finished. The loaded record averaged
3.915 ms per SubmitCommand and 3.317 ms per final synchronization, versus
4.542 ms and 3.648 ms in the preceding similar 0.1.818 workload. Direct
publication fell to 0.149 ms. The new dominant cost is declared read
synchronization at 2.815 ms per submit, including 1.914 ms of cache cleaning.
The driver cleaned about 55 MiB across roughly 3,500 direct 16-KiB pages per
submit. Backing retention costs 0.383 ms, plan validation 0.338 ms,
materialization 0.099 ms, and VM publication 0.103 ms. Eliminate repeated
declared-page census and cleaning first; then collapse repeated retention/UAT
resolution and the remaining validation walk.

The bounded stability gate still failed, but with a different exact stop. A
roughly 105-second Steam plus continuous-cursor task ended in bugcheck `0x101`
(`CLOCK_WATCHDOG_TIMEOUT`). `KiBugCheckData` names processor 8. CPU 0 stopped
in `KeAccumulateTicks -> KeBugCheck2 -> xHalHaltSystem`; all peers accepted the
bugcheck freeze request and parked in `KiCheckStall`. KMD emitted zero
broadcast IPIs during the preceding capture, so the removed per-submit
`KeIpiGenericCall` is not this failure's trigger. Preserve the live EL2 and
all-CPU evidence under `build/gputriage/irqstall-20260823-083135/`; fix the
processor-8 timer/interrupt transport separately from the submit hot path.

Idle and completion admission are still wasteful. The clean interval produced
46,201 scheduler-DPC generations for 1,571 real submissions and 4,644
completion drain passes, 4,618 of them empty. After declared-page publication,
demand-gate these producers until an idle desktop is actually idle.

The KMD SHA-256 is
`5C887E56FA18273ABBC81C07AC4244E32B08DCCCCBCF8712472FD22D7DC9D3473`;
the packaged Honeykrisp SHA-256 is
`629AB6EF3215A3F0DA13D8DB934478C6ED282BF9EE9F97B782FB71FB27370407`.
Exact performance evidence is `build/gputriage/819-delta.txt`; the complete
iteration record is in `drivers/AppleAgxWddm/HARDWARE-ITERATIONS.md`.

### 0.1.810: submit regression repaired; empty-ledger TDR remains

0.1.810.0 is the sole ranked `oem350.inf`. It restores the two previously
hardware-proven Honeykrisp optimizations that were accidentally absent from
the 0.1.809 branch: native D3DKMT timelines and lazy driver-owned image-plane
mapping. They are cumulative with 0.1.809's exact dirty/conservative worksets.
The package also carries the already-staged Triton/DXVK bundle; KMD behavior is
otherwise unchanged apart from the mandatory version bump.

The regression repair is a large measured win. Before the logon TDR, 153
submits averaged 1.697 ms total, 0.935 ms final synchronization, and 0.764 ms
direct read-cache publication. Final synchronization considered 210,175
16-KiB candidates, or 21.46 MiB per submit, with 11,707 duplicates. Relative
to 0.1.809, candidate traffic fell 84.3%, total SubmitCommand CPU time 74.5%,
final synchronization 82.7%, and read-cache publication 82.1%. Keep native
timelines, lazy image mapping, and exact worksets enabled by default.

Stability remains negative. The operator moved the new hardware cursor from
desktop entry until the panel froze. All 334 cursor DCP transactions completed
exactly: DCP transaction depth returned to zero, A407/A408/D589 counts matched,
and there were no reply, token, overlap, length, or event-queue errors. The
cursor protocol is therefore not the direct failure. The same empty-ledger TDR
recurred: all 153 hardware submissions completed, all six preempts retired,
the fence census was empty, no GPU fault was reported, and scheduler-DPC
generations matched. Recovery again stopped at stage 21 with
`STATUS_DEVICE_HARDWARE_ERROR`, poisoned the firmware, and DWM faulted in
`udwm.dll` with `0xc00001ad`.

The strongest next stability/performance lead is DPC amplification. Every
required vblank, display-terminal, and cursor completion enters the shared
WDDM DPC, which unconditionally queues mailbox work and can drain the GPU
completion ring even when the DPC had no mailbox reason. In this failed boot,
153 submits produced 7,972 scheduler-DPC generations and 13,154 mailbox
drains; cursor motion can amplify the unrelated work without corrupting DCP.
Reason-gate mailbox/completion servicing while preserving the cursor path,
then hardware-gate it. After stability, continue with cache-class-qualified WC
publication; 0.935 ms final sync and 21.46 MiB per submit are still too high.

The KMD SHA-256 is
`6EAEAAC3BE0208F69F22304B843B7F8B77F6D64447364A9323C0E079E5DF8A29`;
the packaged Honeykrisp SHA-256 is
`9BA2BF0B8A002DCC0D58BE25D21715652F550898CEFD0457449E14B16894855C`.
Evidence is under `build/gputriage/cumulative-hk-810/`.

### 0.1.808: one-second DCPEP allowance ruled out latency

0.1.808.0 is installed as the sole ranked `oem350.inf`. It retains 0.1.807's
Asahi endpoint order and dirty-epoch containment and changes only the DCPEP
InitComplete deadline from 500 ms to Asahi's one-second AFK
application-endpoint allowance. The outer whole-DCP deadline remains separate;
no timing, mode-selection, scanout, or GPU submission code changed.

The physical-reset default-120 boot ended `CM_PROB_FAILED_POST_START`.
SYSTEM endpoint `0x20` completed successfully. DCPEP transmitted `SetShmem`
word `0x0100100100000040` for DVA `0x10010010000`, then received exactly zero
endpoint messages and zero callbacks through 66 polls / 1,011,541 us. Boot
returned at RTKit stage one without entering iBoot AFK. IOMFB and timing
selection never ran, so the result is independent of the requested refresh.

This rules out a merely slow endpoint and rejects any further blind timeout
increase. Keep the endpoint ordering and terminal dirty-epoch rule; next diff
the DCPEP shared-memory mapping, coherency/barriers, SetShmem doorbell, and
firmware-epoch ownership against Asahi. The later mode-path discrepancy is
also concrete: Asahi retains DCP `TimingElements`, programs the selected
timing/color IDs through IOMFB A412, and uses nonzero A408 timestamps for the
J414s 120-Hz workaround, while this driver currently discards the catalog and
uses iBoot `SET_MODE`. Repair transport first, then replace that hybrid with a
native IOMFB 60/120 path.

The KMD SHA-256 is
`28205288D17CF35FA1673E50FBFE53ED2F12DBDF3AD287A44BA6E1FF8DF3E14A`;
the packaged Honeykrisp SHA-256 is
`A5F3EBC00ABE282D5F3421C506ED0BBFE696C8986CA86D70D9CF214C79E393C9`.
Evidence is under `build/gputriage/808-120-1s/`; the start record SHA-256 is
`1CCA57DC15FB42CD9993BE305C3A64FAD0FD4302451C0A4FC367097FC983054D`.

### 0.1.806: publication fixes built; 120 Hz default blocks DCP startup

0.1.806.0 is installed as the sole ranked `oem350.inf`. It keeps 0.1.805's
allocation-granular read-retention fast path and fixes both halves of the
publication/preempt failure. AGX TX-channel `rptr` is firmware-owned, so
publication validation now accepts only cyclic forward consumer progress
through the prior host `wptr`; regression and consumption of the newly staged
entry still fail closed. The transient DeviceLock-held publication counter now
retires on every SubmitCommand exit. Durable queue/completion ledgers, rather
than a vanished CPU stack, retain accepted work. The source-only Python tests
were also deleted: 8,658 lines of source-shape assertions and their runner
hooks are gone, while compiled behavior, sanitizer, parser, and ABI suites
still pass.

The unified display work also carries a default-on fixed-120 policy, gated on
IOMFB `first_client_open`, with explicit `EnableFixed120Hz=0` as the 60 Hz
hardware bisect. Hardware rejected that default before the timing selector ran.
Two physical-reset boots with the value at one failed StartDevice at iBoot AFK
handshake. The second exact record sent DCPEP `SetShmem` at DVA
`0x10010008000`, then received zero endpoint messages for 515.553 ms; DCPEP
returned `ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT`, iBoot AFK also timed out, and the
adapter ended `CM_PROB_FAILED_POST_START`. Timing count remained zero and
IOMFB never opened, so no 120 Hz mode-selection code executed.

The same signed 0.1.806 binary with only `EnableFixed120Hz=0` cold-booted to
`CM_PROB_NONE`. DCPEP received `InitComplete` in 47.799 ms, IOMFB opened,
DWM/Explorer stayed responsive, 154 GPU submissions completed, and scanout
reached 145/145 with no TDR or new dump. Re-enabling the value and physically
resetting reproduced the endpoint silence. The registry correlation is not a
valid source-level cause: the stored policy boolean is first read only after
both failed handshakes. The concrete Asahi divergence is endpoint order.
Linux calls `systemep_init()` before `iomfb_start_rtkit()`, and m1n1 starts
endpoint `0x20` before `0x37`; Windows starts DCPEP `0x37`, waits for
`InitComplete`, and only then starts SYSTEM `0x20`. Fix that ordering in
0.1.807, keep the 120 implementation, and validate 60 plus 120 separately.
The existing A408 packer already carries Asahi's actual J414s fixed-120 trick:
the chosen 120 timing is marked VRR and all three swap timestamps are set to a
non-zero constant. This is not merely a pixel-timing switch. The publication
fixes remain built but are not yet load-qualified because the default
configuration never reached the GPU submit path.

The 0.1.806 KMD SHA-256 is
`4DF8EBAD3A5E8F3CF37AE2A24EE43B4DDFCB3977601AFDD34E818BE45261D2AB`;
the packaged Honeykrisp SHA-256 is
`AD9835132D3DD10A049870457489BB62D34AC1CEFE6243262C53F5EA85D45CDE`.
Evidence is under `build/gputriage/806-start-fail/`,
`build/gputriage/806-60-control/`, and `build/gputriage/806-120-repro/`.

### 0.1.805: read-retention fast path accepted; preempt/publication race remains

0.1.805.0 is installed as the sole ranked `oem348.inf`. It keeps one mapping
lifetime reference per distinct shadow allocation for an exact complete
submit-read vector. The cache key is the VM identity, page-table mutation
generation, and byte-exact ordered vector. Page-table mutation, allocation
destroy, and VM teardown invalidate the cached snapshot. Overlapping firmware
submissions share one active allocation reference until the last borrower
retires; allocation-failure paths retain the old exact per-page implementation.

The first cold boot reached the desktop with `CM_PROB_NONE`, DWM and Explorer
responsive, and diagnostics v126 at exactly 12,440 bytes. Before the existing
preemption failure stopped the GPU, 143 submissions produced 97 exact cache
hits and 46 misses. Those hits avoided 1,285,977 native-page visits and 237
allocation acquisitions. Across the whole boot, only 69 distinct allocation
references were acquired. Read-retention cost was 270,938 ticks total, or
0.079 ms per submit, down from 1.309 ms in the accepted 0.1.804 bracket.
Measured whole SubmitCommand cost was 1.549 ms per call, down from 2.741 ms;
workload mix differs, so the exact total is directional rather than a formal
same-scene A/B. The KMD SHA-256 is
`48DA85FD282611F3FE60887656C9F36A075C73A2BD463EA975DE5CC8A6898D58`;
the packaged Honeykrisp SHA-256 is
`184D374916B0D942F1DFEDC6D0A3B0CFC69C1326024D63C701B6963B61AC4C38`.

Stability is negative and the optimization remains enabled. The desktop
initially rendered better, then froze before the Steam bracket. The normal
diagnostic escape blocked after the adapter wedge, while the persisted
registry snapshot remained readable over SSH. It proves this is the existing
preempt/publication race: a TDR arrived while the submission-publication owner
remained live, preempt acknowledgement remained at FIFO depth one, all
scheduler-DPC generations were acknowledged, and recovery poisoned the
firmware before the last-resort restart stopped at
`ASC_REBUILD_GRAPH`/`STATUS_DEVICE_BUSY`. The record has
`accepted=0`, `publication_in_flight=1`, preempt `depth=1`, zero outstanding
fence census, no GPU fault, and owner mask `SUBMISSION_PUBLICATION`. The last
transport snapshot is committed and irreversible; independently, the first
SubmitCommand failure is publication-prepare stage 31 with
`STATUS_DEVICE_HARDWARE_ERROR`, followed by failed publication rollback at
poison site 17. Fix that rollback/preempt boundary forward on top of 0.1.805;
do not restore the per-page retention architecture.

### 0.1.804: acknowledged preempts retire in the idle-tail case

0.1.804.0 was installed as the sole ranked `oem306.inf` and remains the
accepted stability baseline. The recurring 0.1.803 Steam failure was an idle-tail lost
wake, not failed AGX cancellation: `DMA_PREEMPTED` had been published and its
scheduler DPC generation acknowledged, but the completion-work predicate
rejected `WAIT_DPC` after all ordinary GPU and fence work drained. No PASSIVE
owner remained to pop the preemption FIFO, so Windows eventually TDR'd an idle,
healthy GPU. 0.1.804 treats an acknowledged `WAIT_DPC` generation as pending
PASSIVE work while preserving the existing admission and replay rules.

The cold-boot hardware test ran Steam for 90 seconds, below the two-minute
limit. It completed 224 SubmitCommand calls, 222 final-sync passes, and 170
exact scanouts. The adapter stayed `CM_PROB_NONE`; DWM, Explorer, and all Steam
processes remained responsive; and diagnostics recorded zero TDRs, GPU faults,
submit failures, firmware-down transitions, mailbox poison, scanout mismatch,
or WER entries. Boot-time preemption state reached scheduler-DPC generation
six and retired to `transaction=0`, which exercises the repaired idle tail.

The stability fix does not regress the 0.1.803 fast path. The measured bracket
cost 2.741 ms per SubmitCommand, 0.463 ms per final sync, and 0.044 ms for the
UMD-declared source. It considered 357.1 native pages or 5.58 MiB per successful
sync. Read retention is now the largest measured stage at 1.309 ms per sync.
The KMD SHA-256 is
`7C908CED51F2A4998C0B5431912793EB536CD4BA006BEBEF9C72C084548B7AB2`;
the packaged Honeykrisp SHA-256 remains
`A09C5B173667CA24FFFD239BB2195D5D3C4B2DB6065D4A302878C857F4DCAD4C`.
Evidence is under `build/gputriage/preempt-retire-804/`.

Keep 0.1.804's preemption retirement and lazy image mapping enabled by default.
The next performance iteration should eliminate the all-live read-retention
walk, followed by cooperative private DXVK producer epochs and exact dirty
ranges. Arbitrary Vulkan and all shared/imported/exported allocations remain
conservative.

### 0.1.803: image-map waste removed; preemption still fails

0.1.803.0 is installed as the sole ranked `oem348.inf`. It retains native
timelines and adds Honeykrisp commit
`44d18765ff6bd3cae65fe20a334d01a8918ddbbf`. Image binding now stores BO and
allocation-offset metadata without raw CPU-mapping every plane. Actual host
image copies map private planes through tracked ownership on demand, invalidate
conservative source spans, and publish allocation-relative destination spans.
Raw Vulkan and foreign mappings remain whole-BO conservative. The KMD SHA-256
is `033BDACDFD7BCB47DEF20FC7F2B268A8A3FC6ABBAC3CDAAE475369C7AE9B1801`;
the packaged Honeykrisp SHA-256 is
`D4CEE3CA6B44938C5962111C96F0EE0D24BDE032A0C5AC8A8C4B5E6CF07C1EBC`.

This is the largest synchronization win so far. Two independent cold-boot
Steam brackets measured 5.34 and 5.67 MiB of candidate native pages per
successful submit, down from 207.15 MiB on 0.1.802. UMD-declared sync cost fell
from 12.402 ms to 0.043--0.055 ms, final sync from 12.750 ms to 0.598--0.789 ms,
and total SubmitCommand CPU cost from 15.274 ms to 3.285--4.323 ms. Both runs
had zero submit, backing, allocation, elastic, or physical-census overflow
failures. Keep lazy image mapping enabled by default.

Both brackets eventually reproduced the parallel preemption failure. The first
completed 233 SubmitCommand calls and 225 exact scanouts; the second completed
181 calls and 175 scanouts. Each then recorded one TDR recovery attempt at
stage 21 with `0xc0000483`, firmware-down five, and mailbox poison one. DWM
restarted after the same secondary `udwm.dll` `0xc00001ad` exception. The
repeat makes 0.1.803 a negative stability iteration even though its bounded
performance result is accepted. Evidence is under
`build/gputriage/lazy-image-803/`.

A dedicated branch owns preemption recovery. The main performance line should
now attribute and eliminate the remaining raw DXVK allocator mappings. DXVK
persistently maps private 4--64 MiB host-visible chunks; Honeykrisp currently
treats each raw mapping lifetime as a new whole-BO CPU producer on every
submit. Add an opt-in private allocation contract, exact suballocation write
ranges, and producer/clean epochs. Arbitrary Vulkan and every shared, imported,
or exported allocation remain fail-safe RAW. Replace the ninth-disjoint-range
whole-BO collapse with smallest-gap superset compaction, and never clear a
newer producer epoch after an older submit succeeds or fails.

### 0.1.802: native WDDM timeline accepted

0.1.802.0 was installed as the sole ranked `oem306.inf`. It retains the accepted
0.1.801 KMD allocator and adds Honeykrisp commit
`4a05883604a7e65f1dc6d9e1704b52e5e903be95`, which advertises D3DKMT
wait-before-signal semantics through the generic sync provider. Mesa therefore
selects native Vulkan timelines and immediate queue submission instead of its
assisted `THREADED_ON_DEMAND` worker. This removes the redundant worker hop and
the stale-`hk_cs` command-buffer race proven by the 0.1.799 DWM dump. Linux/DRM
provider behavior is unchanged.

The clean retry cold-booted with `CM_PROB_NONE`, DWM and Explorer responsive,
and completed a 45-second Steam bracket with 196 SubmitCommand calls, 194
successful final-sync passes, and 171 exact scanouts. There was no TDR, GPU
fault, submit failure, firmware-down state, mailbox poison, allocation failure,
elastic backing, cached spill, DWM restart, or application WER entry. After
Steam exited, the adapter and both shell processes remained healthy.

One earlier run is deliberately preserved as contaminated evidence. Suspending
DWM to take a full process dump coincided with a TDR after six submissions;
recovery failed at stage 21 with `0xc0000483`, and DWM restarted after a
secondary `udwm.dll` `0xc00001ad` exception. The clean cold-boot retry omitted
the invasive dump and did not reproduce the failure. Do not attach a full
debugger/dump writer to DWM during a bounded GPU stability test.

0.1.802 is performance-neutral at the KMD boundary, as expected. The clean
bracket spent 15.274 ms per SubmitCommand, including 12.750 ms in final sync.
The UMD-declared source alone cost 12.402 ms and still considered 207.15 MiB
per successful submit. Workload timing differs from 0.1.801, so do not infer a
regression from the small absolute change; the same false whole-BO source still
dominates. Evidence is under `build/gputriage/native-timeline-802/`.

The next measured target was Honeykrisp commit `9318963eb9401483eb106032630e5ce487103e32`:
stop raw-mapping every image plane at bind and publish exact host-copy spans.
Its combined hardware result is recorded above. Next add cooperative DXVK producer tracking.
DXVK currently persistently maps 4--64 MiB host-visible allocator chunks;
Honeykrisp treats each raw mapping lifetime as a fresh whole-BO CPU write on
every submit. Only opted-in private DXVK allocations may become tracked.
Arbitrary Vulkan, shared, imported, and exported mappings stay conservative.
Publish changed suballocation spans and producer epochs immediately before
`vkQueueSubmit2`, retain dirty state on failure, and replace the eight-range
whole-BO collapse with smallest-gap superset compaction.

### 0.1.801: indexed heap accepted; final synchronization exposed

0.1.801.0 was installed as the sole ranked `oem348.inf`. It cold-booted to the
desktop with `CM_PROB_NONE`, DWM and Explorer responsive, and diagnostics v125
at exactly 12,336 bytes. The KMD SHA-256 is
`A3D21878FA2EC5AD274C04C5E517F9AFE51F86B1F134F2213562348B02E38FF2`.
The complete normal and ASan/UBSan suites, 427 contract checks, 689 completion
checks, ARM64 `/O2 /W4 /WX`, code-generation and stack audits, package gates,
catalog coverage, and signing passed.

The firmware heap now maintains a DVA-ordered occupied list, a two-level
free-slot bitmap, a FIFO garbage queue, and bitmap rollback membership. In the
45-second Steam bracket, 9,044 reservations averaged 140.25 occupied-node and
155.84 gap visits; every free-slot lookup took one bitmap lookup. Global plus
VM reserve cost fell from 11.681 ms per SubmitCommand on 0.1.800 to 0.0425 ms,
about 275x cheaper. Whole SubmitCommand CPU cost fell from 20.292 to 13.665 ms.
The indexed allocator is accepted and remains the default.

The same bracket completed 224 SubmitCommand calls, 222 final-sync passes, and
197 exact scanouts with no TDR, GPU fault, submit failure, firmware-down state,
mailbox poison, allocation failure, elastic backing, cached spill, or DWM WER
entry. After Steam exited, the adapter remained `CM_PROB_NONE` and DWM and
Explorer remained responsive. This is a bounded optimization acceptance, not
the final stability or 60 Hz acceptance.

Final synchronization is now the dominant target: 11.762 ms per successful
submit, about 86% of total submit CPU time, for 13,301.2 candidate native pages
or 207.83 MiB per submit. The UMD-declared source alone costs 11.424 ms. Derived
KMD plan, compute-executable, and render-meta walks cost 0.140, 0.004, and 0.031
ms; direct publication costs 0.161 ms. Land Honeykrisp's lazy image-plane map
and exact host-copy spans first, then independently test v5 validation-only
derived walks. Remove Honeykrisp's redundant submit worker through native WDDM
timeline semantics as a separate stability/performance iteration. Evidence is
under `build/gputriage/indexed-heap-801/`.

### 0.1.800: attribution found the linear heap allocator

0.1.800.0 was installed as the sole ranked `oem306.inf`. It cold-booted to the
desktop with `CM_PROB_NONE`, diagnostics v125 at exactly 12,336 bytes, and KMD
SHA-256
`23CD8E3E07812DD4AD1D0D914B15511D1B24A8A435832EC0D90B6B4CAE54FBB9`.
This version changes no synchronization or allocation policy. It attributes
each backing stage, heap reservation scan, firmware-cache flush, final-sync
source, and direct physical page as candidate, unique, duplicate, or census
overflow. The normal and ASan/UBSan suites, 427 contract checks, 689 completion
checks, ARM64 `/O2 /W4 /WX`, code-generation and stack audits, package gates,
catalog coverage, and signing passed.

The counters changed the optimization order. In the short Steam bracket, only
18 SubmitCommand calls and 16 successful final-sync passes completed before
the existing preemption/TDR failure poisoned the adapter. Even that bounded
window added 2,746 heap reservations and **248,208,896 node inspections**:
90,389 inspections per reservation. Global reserve cost 8.549 ms and VM
reserve cost 3.132 ms per SubmitCommand, 11.681 ms together. This is larger
than every final-sync source combined. Land the indexed heap allocator on
commit `e96be11aaffaeb8851c3c7ec26b3787f8be98958` next. Its validated topology
caps a worst-case reserve at 512 nodes plus 128 gaps, uses a free-slot bitmap,
performs linear rollback validation, and dequeues garbage directly.

Final-sync attribution is now exact enough to order its follow-ups. Over the
same 16 successful submissions, the UMD-declared source cost 5.652 ms and
declared 140.41 MiB per submit. The derived KMD plan, compute-executable, and
render-meta passes cost 0.387, 0.006, and 0.124 ms respectively; direct publish
cost 0.166 ms. The physical census saw 9,495.6 candidate native pages per
submit, 8,979.6 unique pages, and exactly 516 duplicate pages, 8.06 MiB, with
zero census overflow. Honeykrisp's false whole-BO declarations therefore
remain the primary sync target. KMD v5 validation-only derived walks are a
safe secondary win after or alongside lazy image mapping.

The bracket was a stability rejection, not a performance acceptance. Only nine
new presents completed before one TDR attempt failed at ASC restart stage 21
with `0xc0000483`; completion poison became one, firmware-down became five,
mailbox poison became one, and two preemption terminals remained queued. There
was no GPU fault report, backing failure, create-allocation failure, elastic
backing, or cached spill. The instrumentation is observation-only, so preserve
it and fix forward. Evidence is under
`build/gputriage/submit-substage-800/{baseline.txt,steam-after.txt,failure-status.txt}`.

### 0.1.799: keep demand-backed private shadows

0.1.799.0 reached the desktop as the sole ranked `oem348.inf` package with
`CM_PROB_NONE` and the visible name `Apple M2 Pro GPU`. Its KMD SHA-256 is
`26D388F00C318A4FE29AD0DB3ADD45F8CEA34C3A1106AC08BEFC7471B9A4B1D5`;
the retained Honeykrisp UMD SHA-256 is
`736B12939BB9083709FA83649C03D0ADB34583022AE55157A9B3CC6D1B366F2F`.
The complete normal and ASan/UBSan host suites, 689 completion checks, ARM64
`/O2 /W4 /WX`, code-generation and stack audits, package gates, and signing
passed before deployment.

Keep the memory change. Ordinary VM-private, non-shareable allocations now
reserve metadata but acquire physical shadow backing only when a fragmented
16 KiB UAT leaf needs it. Unbind, abort, direct-backing transition, and destroy
return the exact page. Shared, imported, primary, direct, donor, adopted, and
reserved allocations remain eager because their consumers need stable backing.
The fixed pool is split evenly between cached and noncached pages; an eager or
sparse request may spill to the other fixed zone while preserving four donor
blocks. Runtime elastic allocation has been removed from these paths. A spill
records the actual cache type so the driver never creates a conflicting CPU
alias.

The first cold boot reached the desktop instead of reproducing 0.1.798's
contiguous-allocation `0x133`. At the settled desktop, 255 leases occupied
14,897 native pages; elastic usage, elastic failures, and cached spills were
all zero. During the bounded Steam bracket, 293 SubmitCommand calls and 291
successful submissions grew fixed backing by only 2,706 pages, 42.28 MiB.
The run ended at 17,603 leased pages with a 17,711-page high-water mark. It
recorded no backing failure, create-allocation failure, TDR, GPU fault, poison,
firmware-down transition, or display-token mismatch. Elastic usage remained
exactly zero. This closes the driver-created runtime contiguous allocation
failure and leaves the optimization enabled by default.

Submission work is still grossly over budget. In the approximately 50-second
Steam bracket, each SubmitCommand call consumed 15.251 ms of CPU time. Per
successful submit, backing and retention cost 3.818 ms, final synchronization
11.173 ms, materialization 0.109 ms, and publication 0.208 ms. Final sync
declared 206.25 MiB per successful submit. The display path completed all 264
new presents exactly, but the producer supplied only 5.28 presents/s and 5.86
submits/s. The next large optimization is therefore exact dirty and mapping
epochs for final synchronization: deduplicate by physical backing and
direction, skip allocations whose producer epoch has not advanced, and copy
only tracked host-visible ranges. Do not weaken shared/imported lifetime rules
to get there. The present allocation-global fallback ledger has neither VM
identity nor consumer refcounts; Asahi's explicit VM-to-BO mapping lifetime is
the reference for the replacement.

Scheduler wakeups are the second measured efficiency target. Steam added
10,676 DPC requests and 9,199 DPC entries in about 50 seconds, 213.5 requests/s
and 184.0 entries/s, despite only 293 submission calls. Once final-sync
attribution is exact, eliminate idle dependency polling and redundant scheduler
wakes without changing the accepted preemption admission transaction.

0.1.799 is not a complete stability acceptance. DWM first faulted with access
violation `0xc0000005` in `vulkan_asahi.dll` at offset `0xe23b0`. Byte-identical
packaged and unstripped `.text` resolves that RVA to Honeykrisp `queue_submit`
reading `cs->type` while traversing `cmdbuf->control_streams`; the list node is
corrupt or already freed. Treat that as a separate UMD command-buffer lifetime
defect until evidence establishes a causal link to the later system stop.

The machine then stopped at 3:56.776 uptime with the same private all-zero
`0xC8` signature seen under 0.1.798 load. The new dump identifies
`nt!KiInterruptException+0x484` and explicitly shows a clock interrupt replayed
through `KiPlayInterrupt -> KeClockInterruptNotify` before the overflow. Live
HV stacks show another CPU in `MiCopyOnWrite -> MiCopyPage` stalled in
`KiIpiWaitForRequestBarrier`. The prior dump proves the relevant per-CPU replay
list was full with 15 identical priority-13 clock interrupts. m1n1's one-second
asserted-timer repost turns the original lost or stalled Fast-IPI completion
into the fatal overflow. Treat the AIC/Fast-IPI defect as a parallel
platform-stability problem, not evidence to restore eager shadow backing.

The direct triangle result from this run is invalid. The stale guest binary
requested the unavailable D3D debug layer, failed device creation with
`DXGI_ERROR_SDK_COMPONENT_MISSING`, and its wrapper divided the requested frame
count by failure time. Rebuild the corrected binary before quoting any FPS.
Performance evidence is under `build/gputriage/sparse-799-baseline.txt`,
`build/gputriage/sparse-799-steam-after.txt`, and
`build/gputriage/sparse-799-steam-delta.txt`; crash evidence belongs under
`build/gputriage/sparse-799-steam-crash/`. The new minidump is
`082226-18109-02.dmp`, SHA-256
`7890013F2BFE2BD229E360EB8382FB0AEE03A1FB63213F4F843E7B767A61BB38`.

After final-sync instrumentation and dirty-epoch work, measure the indexed heap
allocator described above supersedes this earlier ordering.

### 0.1.796.1 retained VM gain; preemption admission was still open

0.1.796.1 was installed as the sole ranked `oem306.inf` package with
`CM_PROB_NONE` and the visible name `Apple M2 Pro GPU`. Its KMD SHA-256 is
`AFCECBABCA4AA6BC3A90C9AE6101441A86CB586B4B3E265FDB7AE77E01871CC7`.
The cached/coherent VM policy achieved its target before the boot failed: 47
submissions averaged 8.080 ms total and only 0.112 ms in materialization,
versus 17.118 ms materialization in the 0.1.795 warm bracket. AttrIdx2 shared
publication covered 176,324,608 bytes with a release barrier and no cache
clean. AttrIdx0 private publication cleaned exactly 95 native pages with zero
fallback. Keep this implementation.

Windows created the interactive desktop session, but the panel retained a
LogonUI frame after the render adapter was poisoned. Three preempts arrived
while one submission was admitted. None completed immediately; all
notifications and all AGX pipe work eventually drained, but TDR had already
started. Reset failed at ASC restart stage 21 with `0xc0000483`,
`FIRMWARE_DOWN` reached five, DWM faulted in `udwm.dll`, and Explorer faulted
in `dxvk_d3d11.dll`. The display path completed 88 of 88 flips exactly with no
pending or mismatched token, excluding scanout as the first failure. Evidence
is under `build/gputriage/cached-vm-796/boot1/` and
`build/gputriage/logs-20260822-210129-796-logon-stale/`.

### 0.1.795 proved uncached VM clear dominated

0.1.795 is installed as the sole ranked `oem306.inf` package. Its visible name
is `Apple M2 Pro GPU`; its KMD SHA-256 is
`00543E50DAA7A683A4B1613708890363F1849CE4FCF06707942D52DA06E1E540`.
Diagnostics v123 times validation, dry-run, global clear, VM clear, and command
writes inside the portable materializer and counts exact cleared bytes. The
clock callback is disabled below diagnostics level one, and submission policy
is unchanged.

The warm 23.084-second shell bracket advanced 412 submits and 208 exact
presents, or 9.01 presents/s. Total submit cost was 36.443 ms/call:
backing/retention 11.550 ms, final synchronization 6.864 ms, and materialization
17.118 ms. VM clear alone consumed 16.998 ms, 99.30% of materialization, while
zeroing 10.76 MB per call through the CPU's noncached mapping at only 632.8
MB/s. Validation, dry-run, global clear, and command writes together cost only
0.116 ms/call. All 33 preempts completed, with no TDR, fault, poison,
firmware-down, submit failure, or display mismatch.

The bundled m1n1 `113ef305` TLBI fast-path candidate also passed a bounded
Steam load. Steam reached nine processes and ran for about 100 seconds; DWM and
Explorer remained responsive in every sample and the previous CPU3
`CLOCK_WATCHDOG_TIMEOUT` did not recur. Per-CPU TLBI counters advanced during
startup, then stopped changing after the burst completed. The settled GPU
sample had 70 of 70 preempts complete and no accepted, publishing, or hardware
poll left.

The next implementation target is now exact rather than speculative. GPU
shared backing must use cached CPU mappings while retaining the independent
GPU UAT shared-coherent attribute. Materialization already overwrites the full
logical VM bindings, so stage only the current transaction's PFNs and perform
one exact clean before firmware publication. Do not clean whole shared blocks:
that could evict stale neighboring CPU cache lines over GPU-owned allocations.
After this change, remove quadratic backing metadata work and then attack final
input synchronization. Evidence is under
`build/gputriage/submit-qpc-795/boot1/` and
`build/gputriage/steam-tlbi-113ef/`.

### 0.1.794 removed duplicate binding clears

0.1.794 was installed as the sole ranked `oem348.inf` package. Its KMD SHA-256
is `FF9D7D6F5F9248191548C6BEBA35EF63EB9A01373D6D708EA88B1B2E2C8605C9`;
the deployed Honeykrisp UMD SHA-256 is
`AC95CD5800E8C28165403BCCEBF620896D8AA1C3C2677629AEB6641945240769`.
It keeps the diagnostics and scheduler behavior from 0.1.793. The deterministic
materialization validation pass is followed by one central clear of every
submission-lifetime global and VM binding. Render and compute no longer clear
the same tilemap, heap metadata, control, user, preempt, cluster, timestamp and
auxiliary-framebuffer ranges again. The retained queue TPC remains outside
those arrays and is cleared only when a fresh generation is allocated.

The normal and ASan/UBSan host suites, ARM64 `/O2 /W4 /WX`, packed-store
codegen, stack audits, package completeness, catalog coverage, and signature
verification passed. The required cold boot reached the desktop with
`CM_PROB_NONE`, version `0.1.794.0`, and the exact packaged KMD hash.

Two identical 12-cycle Start, Search, and Control Center brackets confirmed the
gain:

- first bracket: 23.040 seconds, 406 submits, 209 exact presents, 35.526 ms
  total submit cost, and 16.428 ms materialization cost;
- warm repeat: 23.085 seconds, 397 submits, 199 exact presents, 33.856 ms total
  submit cost, and 15.247 ms materialization cost.

The warm repeat cuts total submit cost by 25.0% and materialization by 47.4%
against 0.1.793. Exact panel throughput rose from 6.12 to 8.62 presents/s, a
40.9% increase. The first bracket reached 9.07 presents/s. All 87 preempts from
the two brackets completed. One repeat snapshot caught one publication in
flight; one second later accepted and publishing counts, the hardware poll,
the legacy terminal FIFO, the preempt FIFO, and the TDR fence census were all
empty. TDR, fault-report, poison, firmware-down, submit-failure, and display
mismatch counters stayed zero.

The optimization is accepted and remains the default, but throughput is still
rejected. Warm-state materialization is still the largest phase at 15.247
ms/call, followed by backing and retention at 10.692 ms/call and final input
synchronization at 7.402 ms/call. The next candidate must split the remaining
materialization time inside the portable serializer before changing policy.
Backing-pool failures added 130 in the warm 23.085-second bracket despite no
new leased pages, so failed fixed-pool search remains a structural target.
Evidence is under `build/gputriage/submit-qpc-794/boot1/` in the 0.1.794
worktree.

### 0.1.793 named the dominant submit costs

0.1.793 is installed as the sole ranked `oem306.inf` package. Its KMD SHA-256
is `D9CABB14037F2076605035C1FF7D52B920ACF83004D4ECEDCA05AD89D98F6B80`;
the deployed Honeykrisp UMD SHA-256 is
`111775CEF5B37C3938673AC57390B23301F78DA9091EA6AEA76BD70B2AFDCF39`.
It preserves the accepted 0.1.792 scheduler repair and adds diagnostics v122:
ten disjoint `SubmitCommandVirtual` wall-time phases, submit and completion
`DeviceLock` wait/hold totals, and read-retention release cost. The package
passed the normal and sanitizer host suites, ARM64 `/O2 /W4 /WX`, stack audits,
catalog coverage, and signature verification before the required cold boot.

A controlled 12-cycle Start, Search, and Control Center bracket completed in
22.712 seconds. It advanced 370 submit DDI calls and 139 exact presents, only
6.12 presents/s. All 43 new preempt requests completed, both scheduler-terminal
FIFOs ended empty, and there was no TDR, fault report, poison, firmware-down,
submit-transport failure, or kick failure. This accepts the instrumentation and
provides a valid performance baseline; it does not accept current throughput.

The bracket spent 400,720,438 QPC ticks in submit, or 45.126 ms per DDI call.
The phase split is decisive:

- materialization: 251,917,371 ticks / 362 calls = 28.996 ms/call;
- backing and retention: 90,113,710 / 362 = 10.372 ms/call;
- final input synchronization: 49,056,356 / 362 = 5.646 ms/call;
- preflight: 7,419,314 / 370 = 0.836 ms/call;
- publication: 1,309,381 / 362 = 0.151 ms/call;
- lock reacquisition: 450,442 / 187 = 0.100 ms/call;
- initial lock wait: 350,992 / 370 = 0.040 ms/call;
- setup, shadow-gate wait, and cleanup together remain below 0.015 ms/call.

Materialization is 64.3% of total submit wall time. The implementation first
zeroes every submission-lifetime global and VM binding, then render
materialization zeroes the same tilemap, heap metadata, control, user, preempt,
cluster, timestamp, and auxiliary bindings again. Those bindings were already
zeroed by the deterministic blanket pass, so the next candidate removes the
duplicate full-range clears while retaining one exact zero-before-publication
for every recycled binding. The backing phase also added 496 failed fixed-pool
lease attempts in this short bracket and remains the next structural target.
Final synchronization stays third until exact dirty-ownership reuse removes
the repeated 5.646 ms clean. Evidence is under
`build/gputriage/submit-qpc-793/boot1/` in the profiler worktree.

### 0.1.791 tracked maps measured; preempt tail failed

0.1.791 is installed as the sole ranked `oem306.inf` package. Its KMD SHA-256
is `74CA58668DFA7560A297CCFBA98E9F6A5EFDF82533F24FE7EEACB86AA8E77802`;
the deployed Honeykrisp UMD SHA-256 is
`E69858BD2CBF2F2B86BAD43970EFFFC449F5266DE15FD0FC2C888E9623ACACD0`.
Honeykrisp commit `bba64524945243d92e82fc1e69394aeea70a1d41` is pushed on
`djmesa/aurora/honeykrisp-windows`. It gives only private driver-owned CPU
mappings tracked ownership. The first mapping publishes a complete snapshot;
later command, descriptor, shader, scratch, query, sparse-map and internal pool
writes publish exact dirty intervals. Raw Vulkan mappings and every shared,
imported or exported allocation remain conservative.

The first cold boot produced no visible frames. Its matching v120 record had
zero `SubmitCommand` calls, so the new Honeykrisp path never executed. Boot CDD
completed 32 of 32 copies and display completed 34 of 34 presents exactly, but
one legacy scheduler completion remained queued at fence 33 after deferred
preempt publication. TDR recovery then failed at ASC restart stage 21.

The requested cold-boot retry reached the desktop and provided a valid
baseline-to-stress bracket before any TDR. Over 1,014 synchronized submits,
0.1.791 averaged 26.19 clean ranges, 169.53 MB, 10,347 walked pages, and 5.961
ms of read synchronization. The corresponding 0.1.790 interval averaged
174.87 ranges, 222.33 MB, 13,570 pages, and 7.304 ms. Tracked mappings therefore
cut clean ranges by 85.0%, clean bytes and pages by 23.75%, and read-sync time
by 18.39%. Repeated tracked dirty reuse fell from 101,475,565,568 bytes and
6,193,577 pages to zero. There was no TDR, poison, submit failure, or allocation
failure in the measured window. Keep tracked mappings as the default.

Total `SubmitCommand` time changed only from 36.53 to 35.87 ms per DDI call.
The clean phase is smaller, but it is not the dominant remaining cost. The
second boot later failed at shell-stress cycle 29 with preempt command 215
pending: 215 commands, 214 successful notifications, preempt FIFO depth one,
legacy depth zero, no accepted or publishing submit, all 1,442 hardware
terminals marked, and no submit or kick failure. This is the same scheduler
terminal-handoff class, now in its preempt-only form. Evidence is under
`build/gputriage/tracked-maps-791/boot{1,2}/`.

The immediate stability blocker is the completion-worker to scheduler-terminal
handoff. A ready legacy or preempt terminal must be published before the one
scheduler DPC, including the residual-DPC timer path. After that repair, measure
the unaccounted submit stages and collapse read lifetime retention to one
reference per allocation.

### 0.1.790 proved the capability fix is insufficient

0.1.790 is installed as the sole ranked `oem348.inf` package. Its KMD SHA-256
is `47A5910B20495E2819BADEE3A4164C2CE50E74B80D40B7BDEE96EA9FC0B0ED12`;
the deployed Honeykrisp UMD SHA-256 is
`78430029925BF9B5B0A8B85F887AD4931E29F07C9984A9E090AEA743F177A82D`.
It keeps the 0.1.789 synchronization change and sets
`SchedulingCaps.PreemptionAware=0`, while retaining `MultiEngineAware=1` and
both preemption granularities at `NONE`.

The cold boot reached the desktop and initially looked healthy. The first
matching v120 capture had 171 completed submits, 166 exact presents and
completions, no TDR, poison, firmware-down event, submit failure, kick failure,
or compositor fault. Windows still invoked `PreemptCommand` 13 times despite
the Windows 7 scheduling policy. All 13 happened to reach the driver's natural
global-drain path before the scheduler deadline.

Repeated Start, Search, and Control Center input rejected the fix. At cycle 17,
the matching probe recorded 122 preempt requests, 121 deferred notifications,
and one pending preemption fence at FIFO depth one. That request entered while
two submissions were accepted. TDR recovery failed at ASC restart stage 21
with `0xc0000483`, paging, completion, and mailbox poison latched, and
`FIRMWARE_DOWN` reached five. DWM faulted with `0xc00001ad` in `udwm.dll` and
restarted. All 549 submitted presents had exact completions and no flip was
pending, so this was not a scanout stall.

The capability change was truthful but cannot solve the defect. The Windows 7
policy may still call `PreemptCommand`. The current DDI stores only the OS
preemption fence ID and waits until `AcceptedSubmissionCount`, publication,
and the legacy completion FIFO all reach zero. That is a global idle test. It
does not represent the exact set of DMA buffers that preceded the request.
Later work can therefore keep an older request pending after its covered work
has completed. The current diagnostics do not yet prove whether that happened
to request 122 or whether one of its covered submissions itself missed the
deadline.

The next iteration must retain `PreemptionAware=0` and replace global-idle
notification with an exact request boundary. Each queued preempt needs the
node, engine, OS preemption fence ID, and the last scheduler submission fence
covered by that request. Notify `DMA_PREEMPTED` only after the covered boundary
has completed and the matching scheduler DPC has consumed the notification.
Do not report work preempted while firmware may still access its allocations.
If Asahi exposes no hardware stop operation, natural completion of the exact
covered boundary is the only safe temporary implementation.

Keep 0.1.789's single final synchronization boundary and 0.1.791's tracked-map
ownership. After exact preemption passes repeated shell tests, resume
read-retention work.
Evidence is under `build/gputriage/preempt-cap-790/boot1/`.

### Earlier accepted performance change: 0.1.786 submission batching

0.1.786 was installed on the target as `oem348.inf`. Its KMD SHA-256 is
`27429D558D37F7D89C8E26580DC667A14439C4796B688F3BF60307C26F9ED81D`.
The deployed Honeykrisp UMD SHA-256 is
`2BB6DCE3B22ABC281F375973E59C99CDFB058885FE497093D579D0559A01DEC4`.
The package is built, signed, locally verified, and passed the full host test
suites. DWM and Explorer are alive after the required cold boot.

Honeykrisp now batches up to 64 firmware commands into one D3DKMT submission
on Windows. This is the production default, not a runtime experiment. Linux
retains its existing single-command default and opt-in batch control. The Mesa
source is a normal branch, `aurora/honeykrisp-windows`, in
`/Users/dj/Developer/Asahi/worktrees/mesa-aurora-honeykrisp`; Aurora's build
uses that checkout directly and retains the historical patch stack only as a
reproducibility fallback.

The hardware Start test completed 15 Ctrl+Esc cycles in 20.674 seconds. It
recorded 72 submits and 17 presents, or 4.24 submits per present and 0.82
presents per second. The 0.1.785 Start baseline was about 13 submits per
present, so batching removed most of the artificial submit amplification. No
TDR, GPU fault, mailbox failure, or poison counter changed. The desktop cadence
is still unacceptable, so 0.1.786 is a valid optimization but not a performance
completion.

Those 72 submits consumed 1.123 seconds of submit CPU time, or 15.59 ms each.
Read synchronization consumed 202.2 ms and backing retain/finalize consumed
10.36 ms. The same window added 779 backing-pool failures, 481 allocations,
285,474,816 shadow-in bytes, and heavy destroy/free activity. A delayed
Explorer allocation burst also contaminated the nominal idle window. These
results move the next target away from the display path and toward allocation,
shadow-backing, cache-publication, and global-lock churn.

The preceding 0.1.785 observation baseline remains the comparison source. It
measured 664 submits and 51 presents over 30 Start cycles, 480/42 for Search,
and 65/28 for Control Center. More than 90% of synchronized pages repeated in
Start and Search, and direct read flushing alone consumed 1.67 and 3.72 seconds
respectively. Evidence is under `build/gputriage/readset-785/boot1/`.

#### Invalid hang: debugger break-in, not driver evidence

After the valid baseline, the host ran one `gpu-triage.sh` baseline, three
`agx-probe.sh --paging-diagnostics` captures, one compositor-health check, and
one final fast triage. No UI workload, registry change, redeploy, or reboot was
requested by those commands. SSH was already unavailable when the final fast
triage began.

The subsequent attempt to preserve the state with `abg hv state --all
--symbols` entered the m1n1 hypervisor shell and stalled inside
`win_cpu_states` while switching through all guest CPUs. A second state request
queued behind the first. The capture clients timed out, but the in-process
operation kept the guest paused and monopolized the hypervisor command loop, so
even `abg hv continue` could not run. The resulting persistent on-screen hang
was caused by the debugger break-in path and is invalid as GPU-driver evidence.

The deadlocked launcher was terminated by its exact process group and the same
sealed `internal-storage --gpu-initdata` artifacts were cold-booted again. That
boot reached Windows and SSH readiness. No post-boot probe or workload was run
because the user stopped the test. Do not use `abg hv state` again until its
active-operation timeout can cancel or unwind an in-progress all-CPU capture.
Normal SSH/serial telemetry must not enter the hypervisor shell.

#### Exact next work

Continue from tested 0.1.788 and keep Windows command batching enabled. The
highest-value 0.1.789 change is an explicit tracked-map ownership class for
driver-internal persistent mappings. Pool, staging, shader, descriptor, query,
event and command storage currently enters through the raw map function, which
sets whole-BO conservative ownership forever. Exact pool/upload write hooks
therefore cannot make those BOs clean. A tracked pointer may become precise
only when every CPU writer marks a covering interval; Vulkan host mappings,
imports, exports, and any pointer that escapes the driver remain conservative.
Cached tracked reuse must publish one whole-BO snapshot for the new lifetime,
then return to precise interval ownership after that snapshot is accepted.

The next KMD target is read lifetime retention. Keep the complete live-VA
declaration, but deduplicate shadow ownership by `PAGXW_ALLOCATION`. One
allocation-wide submission reference already blocks every leaf replacement,
paging transfer, and destroy; a 72-byte hash entry per shadow page adds no
safety. Writeback references remain page-specific because they carry actual
dirty/finalization state. Measure DeviceLock wait/hold time before splitting
the adapter-wide lock, and move the UMD `WaitFromGpu` before the short clean
handoff gate because no dirty state has been detached at that point.

Sparse fallback-shadow provisioning is implemented and host-verified in the
isolated `codex/gpu-sparse-shadow` worktree at commit
`9a87c2cf7d23542b1063dc85d156ad9cff53b496`. Ordinary private BO admission
leases metadata only; the first fragmented leaf leases one 16 KiB page through
prepare/commit/abort ownership. Shared/imported, GDI, primary, donor, adopted,
direct-scanout and non-private allocations stay eager. Integrate it as its own
hardware-measured iteration, not as an unmeasured rider on 0.1.788.

After tracked dirty state, per-allocation retention, and sparse shadows are
proved, audit CPU reads before moving write-only pools to write-combined memory
following Asahi's GEM policy. The larger local-memory segment architecture in
`../GPU_MEM_PLAN.md` remains available if shadow traffic still dominates. Do
not mix this work with scanout behavior, 120 Hz, brightness, VRR, HDR,
capability advertising, or WDDM-version changes.

Two static follow-ups remain outside this hardware iteration. The powered-off
completion-abandon path must not read ASC `CPU_CONTROL` after both PMGR domains
are off, and the lifecycle test must stop endorsing a return from
`STOP_FAILED_CLOSED` to `LIVE` after retry failure. Full TDR restart remains a
separate unproved iteration.

The worktree also contains unrelated staged AuroraAppBar changes and unstaged
`drivers/AppleSdHost` changes. Do not stage, modify, discard, reset, or stash
them. Commit driver iterations with exact path lists only.

### 0.1.783 hardware result: DCP ownership clean, GPU boot rejected

0.1.783 implements the single-owner DCP transaction model required by the
0.1.782 evidence. Its KMD SHA-256 is
`5749A6AC2E9F741B3771FFF37D7F2EC5F6A9AFE5A9D5E0550136AC34B1BDFBA2`,
and every userspace artifact still matches the preserved 0.1.778 package
byte-for-byte. Diagnostics remain v118 and 11352 bytes.

The first cold boot proves the DCP ownership repair executed cleanly. The probe
and brightness traffic completed as two serialized transactions at queue depth
zero, with `overlap=0`, `context_overwrite=0`, and `token_overwrite=0`. A407
reported 2 pushes and 2 callbacks, A408 reported 2 pushes and 2 accepted
replies, and both D589 messages had the expected 0x6f0 length. Both messages
matched the tracker, reached the notifier, and mapped to their host token.
Current-epoch D589 proof selected the exact completion source.

The same boot is rejected because AGX never became usable. Before DWM could
create a surface, the mailbox worker consumed 1,226 firmware messages while
deferring 1,024 not-ready application doorbells. Its secondary application
ring has only 1,024 usable entries and is drained only after the raw mailbox
loop finishes, so `AgxwApplicationRingPush` overflowed it and poisoned the
mailbox. The exact result was `FIRMWARE_DOWN count=1 first_site=140`,
`mailbox_overflow=1`, `mailbox_poisoned=1`, no accepted allocation, no GPU
submission, and no scanout map or present. A 20-second passive interval changed
none of those counters, and the captured framebuffer was black. No interactive
workload was launched.

This is a bounded-buffer scheduling defect, not evidence against the DCP
serialization. Asahi services firmware messages continuously and does not
consume an unbounded batch into a smaller undrained queue. The next isolated
version must retain the 0.1.783 display changes and add lossless application-ring
backpressure before transport consumption. It must preserve the current raw
message when the completion drain is temporarily owned elsewhere, poison only
on a hard drain or protocol failure, and carry counters proving the relief path
ran. Evidence is under `build/gputriage/ownership-783/boot1/passive/` and
`build/gputriage/logs-20260822-125302-ownership-783-boot1-rejected/`.

### 0.1.782 hardware result: shared DCP transaction corruption proved

0.1.782 is an observation-only build. Its KMD SHA-256 is
`9017C95E1AE7A827046D469EDABFFE8E686CA3DC65CB5BD218804AA2E22FD019`,
and every userspace artifact matches the preserved 0.1.778 package
byte-for-byte. Diagnostics are v118 and 11352 bytes. The package changed no
timeout, queue depth, ownership rule, capability, or presentation policy.

The cold boot reproduced the scanout freeze before any UI workload. The first
probe read 11 submitted presents, 10 completions, pending token 13 at generation
11, and all eight later flip slots busy and ready. AppleDisplay had started 15
A407 transactions: one probe, three brightness operations, and eleven V3
presents. Three independent top-level transactions overlapped, with three
shared-context overwrites and three live token-pair overwrites. The first exact
collision was a brightness transaction followed by a V3 present at command
depth 1 while host token 12 and DCP id 26 were still live and SwapCore still
reported the swap pending. Both top-level pushes succeeded.

The completion delivery path after DCP is clean. All 11 raw D589 messages had
the expected 0x6f0 length, all 11 matched SwapCore, all 11 reached the platform
notifier, all 11 mapped to a host token, and all 11 entered the AppleDisplay
event queue without a drop. The loss is earlier: A407 recorded 15 successful
pushes but only 13 callbacks, and A408 recorded 13 pushes but only 11 accepted
replies. The shared singleton context and token pair are being overwritten by
independent asynchronous transactions.

A later no-input query still read 11 presents and 10 completions with the same
pending generation and full flip queue. During that passive interval one TDR
failed at stage 21 with `0xc0000483`, poison and completion poison latched,
`FIRMWARE_DOWN` reached five, and DWM faulted with `0xc00001ad` in `udwm.dll`.
0.1.782 is rejected as a release and accepted as a conclusive diagnostic build.

The next isolated fix is narrow: serialize independent top-level DCP
transactions before any shared context or token write, and keep per-swap host
identity until exact D589 retirement. Do not combine that change with physical
visibility, memory-architecture, queue-depth, timeout, or capability work.
Evidence is under `build/gputriage/completion-782/boot1/` and
`build/gputriage/logs-20260822-085857-completion-782-boot1/`.

### 0.1.781 hardware result: ownership branch proved, build rejected

0.1.781 keeps the 0.1.780 ownership fix and adds exact counters for every
occluded-retirement and retry-reference branch. Its KMD SHA-256 is
`3FEE6977F7BD12CB466D3FFBE8DD974D426D9B8056349132C20B663D112837B8`.
The Triton, DXVK, Honeykrisp, and Vulkan ICD files match 0.1.778 byte-for-byte.

The first cold boot lost one display completion before any workload:
`presents=11/11`, `completions=10`, and every occluded counter stayed zero. The
second cold boot was healthy at baseline: `presents=106/106`,
`completions=106`, source visible, and no TDR, fault, or poison. Thirty Start
cycles and one closing toggle advanced scanout to `258/258` with 258
completions and no TDR. They did not enter the occluded helper.

A subsequent Search-only interactive run entered the changed branch exactly
once. The v117 local invariants were exact:
`seen=1=immediate+defer=1+0`, `defer=0=success+failure`, and
`retry_ref=0=released+transferred`. This proves the immediate-retirement fix
executed without surrendering a retry reference.

The same Search run is a stability failure. It ended with one TDR attempt,
two reset fault reports, `poison=1`, `completion_poison=1`, five
`FIRMWARE_DOWN` observations, and a DWM restart. Recovery stopped at stage 21
with `0xc0000483`. The run was bounded to 120 seconds, but its harness did not
return an exact completed-cycle count; do not use it as a throughput result.
There was no new minidump. 0.1.781 is rejected as a driver version even though
its immediate-retirement ownership branch is now proved.

The next build must be instrumentation-only. Localize the intermittent missing
DCP completion from raw D589 receipt through SwapCore tracking, token mapping,
AppleDisplay delivery, KMD callback matching, and pending-slot state. Also
record ordered source-visibility transitions. Do not change retirement,
timeouts, queue depth, or advertised capabilities in that build. Boot-1
evidence is under `build/gputriage/occlusion-781/`; boot-2 evidence is under
`build/gputriage/ownership-781/`.

### 0.1.780 hardware result: smoke-clean but rejected as proof

0.1.780 is the first isolated build after this handoff. It fixes one proven
allocation-reference leak in the occluded-flip path: an immediately retired
generation can no longer surrender its FIFO reference into a slot that is then
cleared without a dereference. The package carries the exact 0.1.778 Triton,
DXVK, Honeykrisp, and Vulkan ICD binaries, so the KMD fix is the only runtime
variable. A 0.1.779 package with a rebuilt Honeykrisp binary was rejected before
workload and was not committed.

Hardware smoke-tested the candidate after separate 30-cycle Start, Search, and
Control Center workloads plus a second warm 30-cycle Start run. All four tasks
completed normally. The warm repeat showed no gross one-per-cycle residue:
`allocations 1382 -> 1374`, leased pages unchanged immediately, backing leases
`549 -> 549` after drain, and `destroy_calls - freed = 1` throughout. There were
zero TDRs, fault reports, poison events, uncertain or abandoned flips,
bugchecks, and new dumps.

Do not call the ownership fix verified from this build. Scanout had already
stopped before the first workload, and every display/flip counter remained
unchanged through all 120 cycles. The v116 record did not expose the immediate
retirement branch or the display allocation's reference ownership. General
VidMm allocation and backing-pool counters cannot substitute for that proof.
0.1.781 adds exact branch and retry-reference counters; accept it only if the
changed path is nonzero and the retry-reference invariant balances.

The display freeze is unchanged and now has a sharper signature. The first
source-hide transition left `source_visible=0` and physical scanout fixed at
`presents=11/11`, `completions=10`, while DWM CPU time and GPU submissions kept
advancing. Do not attribute that stop to surface-cache thrash: the boot used
one scanout map. Instrument the source-visibility and occluded-generation state
machine next. Evidence is under `build/gputriage/ownership-780/`.

---

## 1. Read this first: how to not waste a day

Four fixes shipped this session were **wrong**, and each one was only caught
because the fix shipped a counter alongside it that then read zero. That habit
is the single most valuable thing to keep.

- `SWAP_START_FAIL count=0` → 0.1.771's code never ran.
- `isr_ring_backpressure=0` → 0.1.772's code never ran.
- `DISPLAY_ISR_GATE gated=0` → 0.1.773's code never ran (and it bugchecked boot).
- `AgxwDirectFlushPolicy` → knob theory refuted only after the flush-on control.

**Ship the counter with the fix.** If the counter reads zero after a boot, the
theory is dead, no matter how good the reasoning was.

Two more hard-won rules:

- **Bound things by wall clock, not by entry count.** 0.1.773 bounded an ISR
  gate at 4096 entries. During the firmware boot handshake the level line is
  asserted continuously, so the ISR re-enters tens of thousands of times per
  second and blew that bound in under a second, ate the handshake's replies,
  and hung boot. Use `KeQueryInterruptTime`.
- **Never key a decision on an address VALUE being zero.** The first primary
  legitimately sits at aperture offset 0. 0.1.777 did this and hung LogonUI.
  `AgxwDisplayResyncAddress` has carried a comment warning about it the whole
  time.

---

## 2. Current state

### Fixed and verified this session

| version | what | evidence |
| --- | --- | --- |
| 0.1.770 | Pushed A407 `swap_start`; the whole per-present DCP path is async | `swap_start` 11.76 ms → **4.76 us**; `PresentScanout` 12.01 ms → **6.97 us** |
| 0.1.775 | Drain a stopped-but-powered ASC so vector 46 stops storming | `ISR entries/claims` 446135/680 → **12749/3979**; TDR attempts 1 → **0** |
| 0.1.776 | CDD blt source was cleaned but never invalidated, so it copied stale zeros | `CDD_COPY_SOURCE byte_or=0x00` over 47 "successful" blts |
| 0.1.778 | Retirement cookie keys on the content promise, not the address value (fixes 0.1.777's LogonUI hang; does NOT fix the freeze) | see §3.1 |

Committed through 0.1.775 (`e651dc8`); 0.1.776–0.1.778 committed after hardware
test. 0.1.778 boots to desktop cleanly (`presents=184/184`, `TDR attempts=0`) but
does **not** fix the Start-menu freeze — see §3.1.

### The 0.1.775 storm, because it explains a lot of old noise

Vector 46 is the AGX ASC doorbell, level-triggered. Failed in-place TDR recovery
stops the ASC CPU with the I2A FIFO still non-empty. `AgxwMailboxReceiveRaw`
refuses to read a stopped ASC, so the ISR drained nothing, claimed nothing, and
**nothing on the machine could deassert the line** — ~22k interrupts/sec forever,
with two CPUs parked in `HalExtAppleInterruptController.dll+0x6d6c` (the
instruction right after its AIC_EVENT read). `AgxwMailboxReceiveForSilence`
drops only the firmware-liveness check and keeps the power/mapping checks.

Consequence worth remembering: **the submit timeout that fired the TDR was
caused by the storm starving the completion DPC**, not an independent bug. If
you see a TDR, check `ISR_SOURCE unclaimed` before assuming the GPU hung.

---

## 2b. What the operator actually experiences today

Read this before the counters. The machine boots and renders, but it is not
usable as a daily driver, and the two complaints have not moved this session:

> "its still very slow... blanking fix is not there either... i triggered start
> menu, it still goes black. wtf. its still laggy as fuck"

Concretely, on 0.1.778:

- **Laggy.** Submit is **16.33 ms**, so ~61 submits/sec is the ceiling before
  anything else. `PresentScanout` is no longer the problem (6.97 us after
  0.1.770) — submit is, and 54% of it is the read-set flush. **No fix has
  shipped for this yet.** §3.3 is the whole story and it is still at the
  measure-first stage.
- **Flyouts freeze.** See §3.1. Search never displays at all. This is the most
  visible defect.
- **Unstable boots.** ~4 of 8 boots come up wedged and need a reboot (§3.2).

Note the operator describes the flyout symptom as both "goes black" and "frozen"
at different times. Both have been observed and they are not the same failure:
0.1.776 measured genuine forced publications of a zeroed primary (black), while
0.1.778 measured a frozen panel with the present path fully healthy. Do not
assume one term means the other; ask or measure which one is happening.

---

## 3. Open issues, in priority order

### 3.1 Start-menu freeze — TOP PRIORITY, still unfixed after 0.1.777/0.1.778

**Symptom (operator's words): the screen FREEZES, it does not go black.** It
holds the last real frame for exactly as long as the flyout is open, and clears
the instant the menu closes.

Bracketed capture on 0.1.776, operator opening then closing the Start menu:

```
                     before        flyout open        after close
SET_ADDRESS          flags=0x04    flags=0x01         flags=0x04
                     pa=0x2d60000  pa=0x0             pa=0x2d60000
FLIP_PRESENT         206           255 (FROZEN)       257
VSYNC_NOTIFY report  0x2d60000     0x0                0x2d60000
vsync notify count   3021          5740 -> 14280      14280
DISPLAY_FIRST_FRAME  forced=32     forced=78          forced=78
MPO                  checks=0      checks=0           checks=0
```

Chain: opening the flyout makes dxgkrnl transfer scanout ownership with a
**ModeChange** (`flags=0x01`) naming `PrimaryAddress = 0`. The first-frame hold
budget expired 46 times, each expiry **forced** that zero primary to publish, it
"completed", and latched `DisplayFlipDisplayedAddress = 0`. That field is what
`DxgkDdiNotifyInterrupt` hands dxgkrnl as `DXGK_INTERRUPT_CRTC_VSYNC
PhysicalAddress`, and a legacy flip retires **only** by matching that cookie.
Zero matches nothing → no flip retires → DWM's present queue never drains → DWM
stops submitting entirely (`FLIP_PRESENT` frozen at 255). The panel keeps
scanning the last real surface, which is why it reads as a freeze.

MPO is not involved (`MPO checks=0 supported=0` throughout). Every flip is the
legacy `SetVidPnSourceAddress` path.

0.1.778 carries the address-set flags to the completion and latches the
displayed address only when `AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED` (0x6,
FlipImmediate|FlipOnNextVSync) is set. That constant already existed and was
never consulted.

#### THE RETIREMENT-COOKIE THEORY IS REFUTED. Do not re-run it.

**0.1.778 did not fix the freeze.** Operator tested it directly: "yes it still
froze on display while start menu was toggled on. same behavior." Desktop boots
fine otherwise.

The guard itself works as designed — verified across two probes 45 s apart:

```
probe 1:  SET_ADDRESS flags=0x01 pa=0x0        reported_address=0x0
probe 2:  SET_ADDRESS flags=0x04 pa=0x16b0000  reported_address=0x16b0000
```

So the cookie is correctly withheld for a ModeChange and correctly recovers on
the next content-promising flip. The freeze is unchanged anyway.

**Conclusion: `reported_address=0x0` is a CORRELATE of the flyout transition,
not its cause.** The real question is unanswered and should be attacked from the
other end:

> Why does DWM stop submitting flips (`FLIP_PRESENT` frozen) for the entire
> duration the flyout is open?

We are not dropping or rejecting frames — `reject=0` throughout, and dxgkrnl
simply stops calling us. So the next step is to find what DWM is blocked on,
which means looking at the DWM side rather than at our present path:

- Get DWM's user-mode thread stacks while the flyout is open (`abg hv state`
  only gives kernel stacks; something like a user-mode sampler or a WinDbg
  attach via `abg windbg` is needed).
- Check whether DWM is waiting on a D3DKMT sync object / fence we never signal —
  `TDR_FENCE_CENSUS`, `SCHEDULER_DPC` and the syncobj paths during the flyout.
- Check whether the flyout causes an allocation/resource operation we fail
  silently (`CREATE_ALLOCATION_FAILURE`, `BACKING_POOL failures`,
  `ALIAS_MAP_FAIL`) — none were non-zero in the captures taken, but they were
  not sampled *during* the transition specifically.
- Consider that DWM may be waiting for the ModeChange address-set to be
  *acknowledged* in a way we never complete, since we hold it rather than
  publishing it.

#### DECISIVE MEASUREMENT: DWM IS presenting during the freeze, and we complete it

Captured on 0.1.778 with the operator holding the Start menu open, sampling both
the flip queue and DWM's CPU time:

```
            SET_ADDRESS   DISPLAY_FLIP generation/dequeued/completed   FLIP_PRESENT  dwm CPU
 fz1        flags=0x01    0x12a / 0x12a / 0x12a                        200           22.9
 fz2        flags=0x01    0x136 / 0x136 / 0x136                        200           29.5
 fz3        flags=0x01    0x162 / 0x162 / 0x162                        238           33.2
 fz4        flags=0x04    0x170 / 0x170 / 0x170                        243           38.1
 fz5        flags=0x04    0x1b7 / 0x1b7 / 0x1b7                        309           40.5
```

`generation` climbs steadily THROUGH the freeze (298 → 310 → 354), and
`dequeued` and `completed` track it exactly. DWM's CPU time rises the whole
time. So during the freeze:

- DWM **is** compositing and presenting.
- dxgkrnl **is** calling `SetVidPnSourceAddress`.
- We **are** dequeuing and completing every one, with nothing outstanding.

Nothing in the present path is stalled. **Every "DWM is blocked" hypothesis is
dead**, including the four bullets above and the earlier `FLIP_PRESENT frozen at
255` reading from 0.1.776 (that capture caught a different, transient state; on
0.1.778 `FLIP_PRESENT` advances during the flyout).

#### The freeze pattern: it is a COLD-SURFACE cost, not a first-open cost

Operator's full observation, which is more specific than "first open":

> "search never shows though, frozen throughout in all triggers, and next start
> menu trigger also after search always freezes like initial again but
> subsequent work fine with few flakes in between."

So:

| trigger | behaviour |
| --- | --- |
| Start menu, first after boot | freezes |
| Start menu, repeated | fine (occasional flake) |
| **Search, any trigger** | **never shows at all, frozen throughout** |
| Start menu immediately after Search | freezes again, like the first time |

That last row is the tell. A flyout that worked a moment ago goes cold again
*after a different flyout ran*. Something is being displaced.

#### Leading hypothesis: the scanout surface cache is thrashing

```c
#define AGXW_DISPLAY_SCANOUT_SURFACE_COUNT 8u      /* AppleAgxWddm.h:761 */
AGXW_DISPLAY_SCANOUT_SURFACE DisplayScanoutSurfaces[
    AGXW_DISPLAY_SCANOUT_SURFACE_COUNT];           /* AppleAgxWddm.h:1073 */
```

Eight slots. Measured on 0.1.778 across ~30 s of ordinary desktop use:

```
 fz3:  maps=40  get_or_map=354/3/0x0  map_scanout=40
 fz5:  maps=51  get_or_map=439/3/0x0  map_scanout=51
```

`map_scanout` climbs **linearly** — 11 new scanout mappings in 30 seconds. A
working cache over a DWM flip chain plus a couple of flyouts should plateau in
the single digits and then hit. It does not plateau at all.

This explains every row of the table above: DWM's flip chain already occupies
most of the eight slots, so each new flyout surface evicts a live one. Search
apparently needs more or larger surfaces than remain, so it never lands at all;
running Search evicts the Start menu's entry, so the next Start menu is cold
again; and steady-state repeats hit because nothing displaced them.

**Verify before fixing** (cheap, no code):
- Capture `map_scanout` and `get_or_map` immediately before and after a single
  Search trigger. If Search alone burns several slots, the hypothesis holds.
- A miss/eviction counter in `AgxwDisplayGetOrMapSurface` would settle it
  outright and is a tail-appended `LONG64` — see the growth constraint below.

**The fix is NOT simply raising the constant.** `DisplayScanoutSurfaces` is an
embedded array at `AppleAgxWddm.h:1073`, near the FRONT of `AGXW_ADAPTER`.
Growing it shifts every pinned crash-decoder offset after it
(`CreateAllocationFailureCount`, `TdrInPlaceRecoveryStage`, `Identity`) exactly
as growing `AGXW_DISPLAY_PENDING_PRESENT` did during this session. Either:

1. move the array to a separately allocated block referenced by pointer (the
   adapter then grows by a pointer, at the tail), or
2. raise the count and update the pinned offsets *and* whatever decodes crash
   snapshots — do not do this without checking what consumes those offsets.

Option 1 is the safer shape and also removes the cap as a hard limit.

Counters that would confirm it, all tail-appendable: cache hits, misses, and
evictions in `AgxwDisplayGetOrMapSurface`.

### 3.2 Intermittent boot wedge — ~4 of 8 boots, UNDIAGNOSED

Presents freeze at 9–13 and never advance, while **render stays healthy**
(submits keep climbing, `TDR attempts=0`, no storm). Restarting DWM does **not**
clear it (tested: fresh dwm pid, presents still frozen at 13/13). A reboot does.

Signature: `presents=N/N completions=N-1`, `FLIP_PRESENT` frozen, `flags=0x01`.

Ruled out already, do not re-run these:
- Not the coherency knob — reproduces with the flush fully on.
- Not fast-startup state — `HiberbootEnabled=0`, `boot type 0x0`, genuine cold boots.
- Not stale coprocessor state — reproduces after a full `abg vdm reboot` power cycle.
- `seeds=0` vs `seeds=1`, `maps=1` vs `maps=4`, and `SET_ADDRESS primary=0x0`
  all correlate but are **not causal** — each appears on healthy boots too. The
  operator notes seed variance is just driver-start timing.

The only reliable wedge signal is whether `presents` advances across two probes
~60 s apart. Everything else misled.

This may be the same root cause as §3.1 (a stalled retirement cookie); check
whether 0.1.778 changes the wedge rate before investigating separately.

### 3.3 Submit cost — the performance work

On a healthy boot: **submit 16.33 ms**, of which `SUBMIT_PERF_READ_FLUSH` is
**8.81 ms (53.9%)** over ~15k pages in ~32 runs.

`PresentScanout` is no longer the bottleneck (6.97 us after 0.1.770). Submit is.

**The waste is temporal, not spatial.** The read set is already CPU-scoped — the
contract requires naming "every CPU-writable GPU range" firmware may read, so
GPU-only render targets and textures are already excluded. The waste is that a
CPU-writable BO is re-cleaned **on every submit** even when the CPU has not
touched it since its last clean. A shader pool written once and read for 1000
frames is cleaned 1000 times. Only a handful of BOs are actually dirtied per
frame, so the realistic cut is ~99%, not ~76%.

**The KMD structurally cannot compute this.** A CPU write never touches the UAT
— the CPU writes through CPU page tables and the UAT is the GPU's page table, so
no UAT leaf bit can ever record it. The direct path is also deliberately
handleless (`STATUS_NOT_FOUND` from the shadow lookup means "no allocation
identity, just clean it").

**The signal already exists and we stopped trusting it.** From
`gpu/honeykrisp-port/README.md`:

> Patch 0061: "D3DKMT executable BOs are created write-back, then each exact
> pool, preamble, linked-shader, and command-staging upload range is published
> with `D3DKMTInvalidateCache` before its GPU VA is consumed."
>
> Patch 0064: "Existing `D3DKMTInvalidateCache` calls remain an eager
> optimization, **not the correctness boundary**."

And `AppleAgxWddmCaps.c` sets `NoCacheCoherentApertureMemory = 1` *specifically*
so VidMm does not omit that transition. So the precise per-range mechanism is
live today; contract v3 layered a conservative whole-BO-every-submit clean on
top of it because per-upload publication was "timing-sensitive".

Two complementary fixes, WC first if the pools are write-only:

1. **Write-combine the write-only pools.** The pages the code comments name
   (Honeykrisp's generated BG/EOT shaders, written through a persistent mapping
   right before submit) are likely write-only from the CPU. Mapped WC, their
   writes never sit in dirty cache lines — they drain through the WC buffer,
   which the submit path already flushes once per submit
   (`AgxwSubmitDrainCpuWriteBuffersIpi`). No per-page clean, no protocol change.
   **Gate:** does Honeykrisp ever read back from those mappings? WC reads are
   punishing. Note `NTAGX_BG_EOT_LOG=1` (patch 0063) does read back, but that is
   a debug path.
2. **Per-range CPU-dirty bit.** `struct agxw_submit_read_range` is exactly 16
   bytes (`{gpu_va, length}`, statically asserted, no spare field), so this is a
   versioned bump to V5 — the path is already V3/V4-versioned with precedent.
   Honeykrisp sets the bit only on ranges it dirtied since their last submit;
   the KMD cleans only flagged ranges.
   **Safety invariant: default-dirty, clear only on a proven clean.** A missed
   dirty bit is silent "AGX observed zero bytes" corruption — a black screen
   with no error.

**Measure before building:** add a counter for how many named ranges repeat
unchanged across consecutive submits. That sizes the win with no UMD change and
validates the ~99% estimate.

### 3.4 `AgxwDirectFlushPolicy` — REFUTED, leave at 0

Registry DWORD on the driver key; `1` skips the read-set clean entirely.

**Result: LogonUI never draws a single frame.** Freezes at the spinner. Two
boots, both dead, `SUBMIT_PERF_READ_FLUSH ticks=0 runs=0 pages=0` confirming the
knob was active. Root cause is the documented one: UMD writes through persistent
CPU mappings never reach AGX, the "AGX observed zero bytes" case.

The clean is load-bearing **for some pages**. The fix is §3.3 (clean fewer
pages), not skipping it. Do not re-run this experiment.

Note the knob boots also showed the §3.2 wedge signature, which initially made
me attribute the wedge to the knob. It is not — flush-on reproduces it.

---

## 4. Diagnostics you will need

`tools/gputriage/agx-probe.sh` dumps the paging-diagnostics record. **Print more
lines than you think you need** — `ISR_GATE mask=0x94` named the vector-46 storm
exactly and sat unread in every capture for four builds because I never printed
that line.

Lines that actually earned their keep:

| line | why |
| --- | --- |
| `ISR_SOURCE unclaimed=/msg0=` | unclaimed ≫ claims means a level line nobody deasserts |
| `ISR_GATE mask=` | 4=!fw_booted 16=!asc_cpu 128=quiescing — names *which* gate |
| `VSYNC_NOTIFY reported_address=` | the retirement cookie; zero here stalls DWM |
| `FLIP_PRESENT entry=/ready=` | frozen = dxgkrnl stopped handing us flips |
| `DISPLAY_FIRST_FRAME held=/forced=` | `forced` counts published never-written primaries |
| `SET_ADDRESS flags=` | 0x01 ModeChange (no content), 0x04 FlipOnNextVSync |
| `SUBMIT_PERF` / `SUBMIT_PERF_READ_FLUSH` | submit cost and the flush share |
| `CDD_COPY_SOURCE byte_or=` | 0x00 means the blt copied nothing |

Contract is at **v118, 11352 bytes**. Adding a field means bumping
`AGXW_PAGING_DIAGNOSTICS_VERSION`, the `_Static_assert` size, `AgxwContractTests.c`,
and the `.py` pins under `drivers/AppleAgxWddm/tests/`.

**`AGXW_ADAPTER` growth:** append at the TAIL only, and update the size assert
(`0x58440` now). Do **not** grow embedded structs like
`AGXW_DISPLAY_PENDING_PRESENT` — that shifts every crash-decoder offset after it
and breaks `CreateAllocationFailureCount`, `TdrInPlaceRecoveryStage` and
`Identity` at once. Use adapter-tail or file-scope state instead.

---

## 5. Build / deploy / boot

```bash
export AURORA_ASAHI_WORKSPACE=/Users/dj/Developer/Asahi/windows-on-apple-silicon

zsh drivers/AppleAgxWddm/build-macos.sh          # zsh, not bash (${0:A:h})
bash drivers/AppleAgxWddm/tests/run-host-tests.sh
bash drivers/AppleDisplay/tests/run-host-tests.sh
AGX_GPU_DIAG=1 zsh tools/internal/driver/build-apple-agx-wddm-package.sh
```

Packaging needs the **guest up** — the `.cat` is built on the guest
(`makecat.exe`), WinPE QEMU is absent. `AGX_GPU_DIAG=1` must match the UMD
manifest or packaging refuses.

Deploy: the operator confirmed **this node does not hot-restart**, so you can
stage onto a live GPU:

```bash
AURORA_ALLOW_LIVE_DEPLOY=1 bash tools/gputriage/deploy-agx.sh build/apple-agx-wddm-stage
```

That skips the no-GPU boot round trip entirely. A **cold boot is still required**
to bind. Without the override the script refuses on `CM_PROB_NONE` and wants
`internal-storage-gpu-noacpi` first.

Boot cycle:

```bash
ssh j414s 'shutdown /s /t 3 /f'      # poll until SSH dies
# the launcher parks at system_reset and must be killed by PID:
abg --json status   # -> m1n1.external_owners
kill <pid>
abg boot run --profile internal-storage --gpu-initdata
```

`abg boot run` is a **warm m1n1 chainload**, not an SoC power cycle. For a real
reset use `abg vdm reboot` (run it alone, after releasing the launcher).

If a deploy reports `CM_PROB_PHANTOM` and `pnputil /remove-device` will not
clear it, the Enum key needs SYSTEM rights:

```powershell
schtasks /create /tn T /tr "reg delete `"HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0`" /f" `
  /sc once /st 00:00 /ru SYSTEM /rl HIGHEST /f
schtasks /run /tn T
```

Serial is intentionally silent — use `ssh j414s`, never `abg windows *`.

---

## 6. Things that look like leads and are not

- **The five-vector DCP block in `DISP.asl`** is superseded. The live generator
  (`AcpiPlatform.c:1895`) grants only `{935}`, and the guest confirms the devnode
  holds exactly `{46, 935}`. Mu is correct; do not change it.
- **`published-GSIV set mismatch`** on every boot is a stale expectation in
  `targets/j414s/launch-windows.sh` (it only adds the DCP set for the
  `internal-storage-dcpirq` name, but 935 is in the default shape as of profile
  ABI v7). Cosmetic.
- **`SET_ADDRESS primary=0x0`** appears on healthy boots too. Last-value artifact.
- **`vkcompute`** cannot run over SSH as an oracle — the ICD needs
  `AuroraD3D11Triton.dll` loaded in-process (`VK_ERROR_INITIALIZATION_FAILED`,
  "AuroraD3D11Triton.dll not loaded in this process").
- **`d3d11-triangle-flip.exe`** requested the D3D11 debug layer, which the guest
  lacks, so it returned `DXGI_ERROR_SDK_COMPONENT_MISSING` and reported a large
  fps for a loop that never created a device. Fixed in
  `gpu/dxvk-port/samples/d3d11-triangle.cpp` (falls back without the flag), but
  the binary on the guest may be stale — rebuild before trusting it.
- **`CDD_PRESENT`** only runs for the **boot spinner**, and not on every boot
  (depends on driver start timing). It is not the flyout path. Do not infer
  flyout behaviour from CDD counters.
