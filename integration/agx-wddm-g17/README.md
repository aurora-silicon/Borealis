# J813 G17 initialization graph and kernel UAT

This is an offline-tested production C resource owner, built into the WDDM
driver source list. It builds both 25G76 initialization roots and their shared
and private data, then maps them through the real kernel UAT transaction code.
There is deliberately no native caller yet: J813 FULL remains refused, and no
INF, firmware startup, guest driver installation or hardware behavior changes.

The owner contains 15 allocations: primary and secondary **initdata** roots,
private and shared clusters (including both main configurations and work rings),
regions A/C, FWCTL, PB and UMA descriptors, QOS, AON PTD, and four completion
buffers. These initdata roots are distinct from the UAT translation roots. The
fixed layout also describes six low/high aliases and 22 MMIO windows. Binding
materializes 43 regions / 237 16-KiB leaves. Every intended leaf and the sentinel
must be provably absent before any graph PTE write, including identical
firmware-adopted MMIO leaves that the generic mapper would accept idempotently. The sentinel is intentionally absent.
The QOS/AON objects occupy the first two pages of the public allocator's dynamic
interval; this fixed policy reserves those pages from future graph allocations.

`agxw_g17_graph.c` owns each backing once; aliases only borrow it. Preparation
validates allocation sizes, overflow, uniqueness and 42-bit physical limits.
Binding requires the 42-bit mapper, performs cache visibility callbacks before
publishing any PTE, and verifies every resulting physical address and protection
using the actual UAT walker. Failure unwinds only this owner's mappings in
reverse order. A failed unmap, partial allocator failure, malformed ownership
metadata or failed rollback retains resources. A failed release leaves the
remaining owner available for a known-safe retry. Explicit external publication
or uncertainty permanently prohibits ordinary release in this API; no reset or
drain success is invented.

The backend contract is intentionally strict. Allocation callbacks must return
writable normal RAM, physically unique across their graph/page-table/other
client allocations, with stable page arrays. A reported allocation failure must
return no ownership; otherwise it is retained. The caller serializes the owner,
keeps both processors stopped, and never lets another mapper mutate its PTEs.
The mapper/owner objects and callback context must outlive retained resources.
These are implementation contracts, not evidence of hardware isolation.

Kernel UAT now supports explicit `{l0_bit=42, oas=42}` configuration, including
map, snapshot/rollback, reconcile, unmap and readback. Root selection and the
highest 64-entry root index are exercised. It rejects noncanonical addresses
and out-of-range roots, table callbacks, payloads and leaf translations. The
existing G14 configure wrapper still uses its original 39-bit geometry and
48-bit address envelope. The mapper's structure size and existing member offsets
are unchanged: its new geometry selector uses one former tail-padding byte.

## Public reference and reproducible validation

[public-sources.json](public-sources.json) records anonymous public URLs, exact
revision/file hashes and license notices. The initialization reference is Linux
`e50ba38b24140fc0751b811ea093c8f843bcec76`,
`drivers/gpu/drm/asahi/m5/initdata.rs`, under its MIT license option. Resource
placement comes from the same revision's `m5/resources.rs`; protection encoding
comes from `pgtable.rs`. No private checkout or proprietary firmware image is
an input. The generated header contains sparse **initialization data**, not
firmware machine code. Retain the MIT attribution/provenance when moving it.

Run from the repository root with Clang, Rust and Python 3:

```sh
python3 integration/agx-wddm-g17/run.py --output build/g17-graph-e2e
```

An offline cache may be supplied with `--reference /path/to/initdata.rs`; its
exact SHA-256 is still mandatory. The runner compiles the unchanged public Rust
file, regenerates and verifies the checked-in sparse data, builds the production
C owner/mapper/UAT with ASan+UBSan, and compares **every byte of all 15 complete
buffers** for zero, nonzero and maximum timestamps. It enumerates all actual
materialized UAT leaves and compares their physical addresses/protections with
the independent public-reference layout. It also runs the existing G14 kernel
mapper replay. `result.json`, compiler logs, commands, source hashes, full
reference/actual buffers and actual PTE lists are retained under the output.

The pipeline injects every allocation failure position, partial ownership,
duplicate backing, wrong firmware, missing visibility callback, invalid OAS,
map/rollback/unmap/release failures, overlapping pre-existing mappings, actual
alias-PTE corruption and publication without drain. It verifies the root-63
reconcile path and rejects a corrupted leaf beyond 42 bits. The latter first
failed against the original generic walker boundary before the wrapper fix.
This is source/host replay evidence, not firmware or Windows rendering proof.

To regenerate initialization data intentionally, run the public reference with
timestamp zero and then:

```sh
python3 integration/agx-wddm-g17/generate.py build/g17-graph-e2e/zero \
  drivers/AppleAgxWddm/core/agxw_g17_generated.h
```

## Next native integration boundaries

1. A validated Aura/Mu handoff must identify J813/T8142 and the 25G76 firmware
   ABI, transfer exclusive ownership of the two ASC instances and six firmware
   memory ranges, reserve those ranges from EFI/Windows, and prove the processors
   cannot DMA while the graph and UAT are constructed. A diagnostic profile
   request is not hardware or firmware identity.
2. Prepare/map both existing firmware DATA areas and crash regions; adopt and
   validate the real published UAT roots. This owner binds one supplied root pair.
   It does **not** yet mirror/adopt the secondary processor's UAT publication or
   supply the primary/secondary crash/data mappings and fixed firmware resources.
3. Implement the public M5 two-instance startup sequence, distinct from G14's
   one-instance firmware transaction. The public live path starts GFX1 then GFX,
   boots RTKit, verifies/adopts roots, constructs the graph, mirrors secondary
   roots, and sends initialization in `[1, 0]` order with the exact bounded ACK.
   Merely populating these buffers does not satisfy that sequence.
4. Wire scheduling, completion/fence/error handling, and reset/retention into
   the mature WDDM lifecycle. A firmware stop request alone is not proven DMA
   quiescence. No G17 accelerated draw, UMD compatibility or recoverable TDR is
   claimed until those contracts and physical execution are qualified.

No new placeholder success path, firmware blob distribution or permissive
hardware gate is introduced to bypass these remaining requirements.
