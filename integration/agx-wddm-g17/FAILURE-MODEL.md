# G17 graph and UAT failure model (before implementation)

This slice builds an owned, unpublished J813/G17G/25G76 initialization graph and
adds profile-aware kernel-UAT transactions. It never starts a processor, opens
a device, installs a driver, guesses an Aura/Mu handoff, or enables J813 FULL.

Failures to exercise through the actual production builder and mapper:

- The wrong firmware profile, malformed allocation, missing backend operation,
  overflow, overlap or >42-bit physical range is admitted before allocation or
  before a page-table callback.
- The two roots have the wrong role, size, version, relative placement or
  secondary-only pointers; main/channel/private/hardware-policy bytes disagree
  with the unchanged, hash-pinned public Rust encoders.
- A constant/template accidentally includes firmware machine code or bytes from
  a private capture. Only public MIT encoder output may become initialization
  data; record the generator, source revision and complete buffers.
- Timestamp relocation changes the wrong field or leaves a baked-in timestamp.
- Low/high alias views use different backing; an allocation is reused, freed
  twice, mapped with the wrong permissions, or released while another mapping
  remains live.
- Allocation or mapping fails halfway through preparation. Roll back only the
  mappings and storage this owner acquired, in reverse order. A failed cleanup
  retains the remaining owner and all prerequisites rather than claiming clean.
- Publication or uncertain firmware ownership is followed by an ordinary free.
  Retain the graph; only an explicit external drain proof may authorize release.
  This slice supplies no hardware drain proof and must not synthesize one.
- The G17 kernel mapper silently uses G14's 39-bit root selection, truncates a
  physical address, permits an overflowing TTBAT/root/table/payload address, or
  rolls back with a different geometry. Reconcile and unmap must use the same
  profile as map. G14 wrappers keep their exact prior behavior and layout.
- A failed table rollback is ignored; an unrelated mapping is overwritten; or
  cleanup frees a table still referenced by a retained graph.

Reference: public aurora-silicon/linux e50ba38b24140fc0751b811ea093c8f843bcec76,
`drivers/gpu/drm/asahi/m5/{initdata,resources}.rs`, and `pgtable.rs`, under
GPL-2.0-only OR MIT (MIT option). The unchanged public Rust encoder is the
independent complete-buffer reference. Any generated sparse initialization
constants must include provenance and remain distinct from firmware images.

The construction result means only serialized, owned initialization resources.
It is not processor readiness, a trusted resource/identity handoff, firmware
publication, draw completion, reset success, or hardware qualification. Exact
remaining native handoff/root-adoption/startup requirements will be documented.

Additional admission case found during source comparison: an existing sentinel
mapping must reject binding, and an unreadable sentinel walk must not count as
proof of absence. Check before any graph PTE changes and preserve foreign maps.

Peer-review ownership case: an untracked pre-existing identical MMIO leaf can
be treated as idempotent by the generic mapper. The graph must never acquire
then unmap that foreign leaf. Require every intended page to be demonstrably
unmapped before the first graph PTE write; an identical mapping is not consent.

Detected allocator contract violation: a duplicate borrowed-root/table descriptor,
invalid table descriptor, or allocation failure returning partial ownership must
not be passed to free_page in G17 mode. Preserve its descriptor and latch recovery;
stop rollback traffic and retain graph/table prerequisites. The G14 path remains
unchanged. This does not claim protection from an allocator that lies undetectably
about distinct physical ownership or successful cache maintenance.
