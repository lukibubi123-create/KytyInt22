# Guest backing alias coherence

## Status

Research design for the `research/memory-residency` branch. This document defines
correctness requirements and an implementation sequence; it does not change runtime
behavior.

## Relationship to resource placement

The backing-alias model is one layer of the broader resource-placement architecture
specified in [resource-placement.md](resource-placement.md). Placement intent and
actual Vulkan heap selection are decided when host resources are created; backing
identity then connects Guest virtual views to those host representations for
coherence. Alias discovery must not be used as a substitute for placement policy,
and choosing Shared memory must not be used as a shortcut around ownership tracking.

## Architectural decision

Guest virtual addresses remain the identity used by resource registration, buffer and
texture cache lookup, and GPU resource tracking. Physical/backing identity is an
additional coherence key, used to connect virtual views that refer to overlapping bytes
of the same backing allocation.

A resource is not promoted into a separate "normal" memory path. Regular Guest memory
operations belong to the central memory-management path from the outset. Fault handling
remains a safety/compatibility fallback, not a peer operating mode.

## Required invariants

1. **Backing-byte identity:** if two mapped Guest virtual ranges refer to the same
   backing bytes, CPU/GPU coherence state for those bytes must not diverge between views.
2. **Virtual resource identity:** Buffer, Texture, and BDA resources keep their virtual
   address identity and existing resource-specific metadata.
3. **Alias-wide ownership:** GPU ownership and pending readback state must be observed
   through every alias before a CPU write can overwrite the shared backing bytes.
4. **Alias-wide CPU visibility:** a CPU write through any view must invalidate or dirty
   every GPU resource view whose contents depend on the written backing bytes.
5. **No false coupling:** unrelated backing ranges must not share dirty or ownership state.
   Propagation is limited to the exact overlapping backing-byte interval, then expanded
   only to the granularity required by each tracker.
6. **Lifetime safety:** mapping/unmapping and alias membership changes must be
   serialized against coherence operations so a stale view cannot be updated after unmap
   or a newly created view cannot miss an in-flight mutation.
7. **Normal-path completeness:** ordinary writes and GPU ownership transitions must use
   this model directly. Fault handling may repair or report exceptional gaps, but must
   not be required for correctness of known, supported mapping classes.

## Existing Kyty structure

- `PhysicalMemory::Map` records each direct-memory view in `m_mappings`, including
  its Guest virtual range and physical backing range.
- `PhysicalMemory::FindMappings` can enumerate and clip all virtual mappings that
  overlap a physical interval. It is currently used by direct-memory release to remove
  all affected views.
- `MapDirectMemory` maps views through the shared Guest backing store; its source comment
  explicitly rejects anonymous fallbacks because they would break aliasing.
- `RenderContext::MapMemory` registers GPU-visible Guest virtual ranges.
- Buffer/Texture caches and `MemoryTracker` currently operate on virtual ranges.
- `MemoryTracker::NotifyCpuMutation`, `TakeDirtiedRanges`, mutation epochs, and hot-page
  handling are coupled to CPU-dirty transitions. Any new dirty source must publish into
  these mechanisms or replace them coherently.
- `RenderContext::HandleFault` invalidates both caches for the faulting virtual address.
  It is not, by itself, an alias-wide coherence operation.

## Proposed state model

Keep two related layers:

### Virtual resource layer

Owns resource-specific facts:
- Guest VA range and resource identity;
- Buffer/Texture format, usage, and cache metadata;
- resource-specific upload/readback scheduling;
- per-view host protection and mapping lifetime.

### Backing coherence layer

Owns facts that must agree for the same backing bytes:
- backing allocation identity and byte offset;
- alias-view membership and clipped overlap intervals;
- CPU mutation generation / dirty publication;
- GPU ownership and pending readback state, at the backing-byte granularity
  required by the guest memory model.

The backing layer should not become a universal replacement for resource lookup. It
provides the shared coherence relation; virtual resources remain the consumers.

## Synchronization requirements

A CPU write is safe only after all overlapping GPU-owned backing intervals have been
resolved according to the existing readback rules. After the write, the mutation must be
published to every affected virtual resource/tracker before those resources can be used
again.

A dirty harvest that happens after a write (for example Linux asynchronous UFFD-WP plus
PAGEMAP_SCAN) can report the mutation, but cannot by itself perform a required
pre-write readback. GPU-owned pages therefore need a protection/ownership mechanism that
still prevents an unsafe CPU overwrite. Async dirty harvesting is an optimization for
ordinary CPU-dirty detection, not a replacement for ownership enforcement.

For hot pages, where the current tracker deliberately permits writes without repeated
faults, the backing mutation generation must still advance or the hot backing interval
must be re-examined before GPU reuse. Existing BDA hot-page semantics must remain valid.

## Implementation sequence

1. **Inventory and assertions (no behavior change):**
   - enumerate direct-memory mappings and their physical overlap groups;
   - identify which alias views are registered with the GPU;
   - add debug validation that overlapping views agree on backing-byte identity;
   - measure group fan-out and lifetime churn without per-frame unbounded logging.
2. **Backing interval model:**
   - introduce a narrowly scoped direct-memory backing-range/alias query abstraction;
   - define lock ordering and mapping-generation rules;
   - cover split, partial-unmap, fixed-remap, and rollback cases.
3. **Coherence integration:**
   - route CPU mutation publication and GPU ownership transitions through backing
     intervals, while preserving virtual resource callbacks;
   - ensure Buffer, Texture, and BDA consumers see the same mutation generation;
   - handle pre-write readback across all overlapping GPU resource views.
4. **Normal dirty harvesting:**
   - evaluate platform-specific mechanisms (including Linux async UFFD-WP/PAGEMAP_SCAN)
     as producers of backing mutations;
   - preserve the ownership protection path and existing fallback for unsupported systems.
5. **Validation:**
   - add deterministic tests for alias writes, partial overlaps, remap/unmap races,
     GPU-dirty conflicts, hot pages, and dirty-log overflow;
   - compare CPU/GPU bytes and tracker state across all views;
   - benchmark normal-path CPU cost and fallback incidence.

## Explicit non-goals

- Replacing all virtual resource indexing with physical-address indexing.
- Assuming every Guest allocation aliases.
- Propagating state to non-overlapping bytes merely because they share an allocation.
- Treating a lower fault count as proof of correctness.
- Enabling asynchronous dirty harvesting before ownership and alias semantics are covered.

## Current implementation boundary

The first runtime consumer now uses the alias snapshot as a fail-closed ownership
guard for clean backing reads (`IsGpuRangeCleanForBackingRead` in
`src/kernel/memory.cpp`). The ordinary non-aliased path remains allocation-free;
direct-memory ranges enumerate their backing aliases, reject a clean verdict if any
view has GPU-dirty bytes, a pending buffer publication, or GPU-modified image bytes,
and revalidate the mapping generation before accepting the snapshot. A contended or
in-flight mapping transaction is not interpreted as an empty alias set.

This is deliberately a read-safety gate, not yet the ownership bridge described below:
it prevents a stale backing read from being certified, but it does not locate and
read back the actual GPU owner through another alias, nor does it route CPU mutations
through a central backing-interval owner. Those remain the next implementation steps.
Do not call `FindMappings` from arbitrary tracker callbacks until the lock order between
memory mapping operations, resource caches, and tracker regions has been established.


## GPU ownership is still the next correctness boundary

The current alias query is not sufficient to make fault handling alias-coherent by
itself. The existing GPU ownership and readback paths are virtual-address indexed:

- `BufferCache::InvalidateMemory(..., write_fault=true)` enters
  `MemoryTracker::InvalidateRegionOnWriteFault`. A GPU-owned range calls
  `BufferCache::ReadMemory`, whose GPU-thread drain resolves the buffer with
  `FindBuffer(vaddr, size)` and consults that VA's GPU-dirty ranges.
- `TextureCache::InvalidateMemory` resolves image aliases through its own virtual
  page table and may preserve GPU-owned image bytes through `KeepGpuBytes` /
  image writeback.
- `MemoryTracker` GPU-dirty/readback-pending bits and the BufferCache /
  TextureCache resource registries are not keyed by backing offset.

Therefore, merely marking every alias VA GPU-dirty is incorrect: a readback requested
through alias A cannot automatically find a buffer or image whose actual GPU owner
is registered at alias B. Worse, if two aliases have independently become GPU-dirty,
blindly reading both back in sorted VA order lets the last publication overwrite the
other's bytes. That is deterministic, but it does not define correct ownership.

The next integration must establish a single coherent owner (or an explicitly
ordered set of non-conflicting owners) for each backing interval:

1. Before a GPU resource acquires write ownership, resolve any previous owner of
   overlapping backing bytes and publish it to the common backing. Then establish
   the new owner with its resource kind, virtual range, and lifetime/timeline token.
2. On CPU read/write through any alias, resolve the owner by backing interval and
   perform the readback through the owner's actual virtual resource identity.
3. For CPU writes, only after all overlapping GPU owners have published, invalidate
   every affected virtual buffer/image view and publish CPU mutation to their trackers.
4. Keep synchronization callbacks outside mapping, cache, and tracker locks. Snapshot
   the alias/owner records, release locks, synchronize on the GPU thread, then revalidate
   both mapping generation and owner generation before committing the transition.
5. If an alias snapshot is unavailable because a map transaction is active, do not
   treat that as "no aliases". The caller must use an explicit retry/repair path; the
   current-VA fault path remains only a safety fallback.

This is why the next patch should not simply loop over aliases in
`RenderContext::HandleFault`. That would improve invalidation coverage but would
still fail to identify the actual GPU resource owner and could silently lose
conflicting GPU writes. The ownership bridge belongs between resource write intent,
backing interval state, and the existing buffer/image-specific readback machinery.

## First alias-aware synchronization consumer

`RenderContext::SynchronizeGpuBackingForRead` now consumes the same backing
snapshot when a strict clean read falls back to GPU synchronization:

- It retains the full requested VA range (including any holes) and adds every
  other alias view returned by the backing query.
- It completes side readbacks and waits for pending backing publications for
  each view without holding the mapping/cache/tracker locks.
- It checks image and buffer ownership through every view. Buffer and image
  owners appearing in the same snapshot are treated as ambiguous until their
  cross-kind write order is represented centrally.
- For buffer ownership, it can read back a unique dirty alias through that
  alias's existing VA-indexed BufferCache entry.
- For image ownership, TextureCache now exposes a GPU-thread readback bridge:
  it schedules the existing full-image download only when exactly one live,
  non-depth image owner is found across all views, the image is safe and fully
  downloadable, and the complete image VA range is covered by the snapshot.
  The caller waits for the image's backing publication, then retires its GPU
  ownership and invalidates clean-image proofs. Multiple image owners, partial
  coverage, unsafe/nonresident images, and missing publication tokens remain
  fail-closed. This deliberately does not choose between image aliases.
- If the source VA and another alias are both dirty, or two distinct aliases
  claim overlapping dirty backing intervals, it refuses to choose a winner.
  It never resolves conflicting owners by iteration order.
- It rechecks every view and the backing-map generation after synchronization.

This is a constrained bridge, not yet the central owner manager. It safely
handles the unambiguous single-buffer-owner case while leaving image owners and
conflicting writers on the existing fallback. The query snapshot is copied
before any waits; no mapping lock is held while resource caches or GPU work are
entered. Cache lookups are allowed on partially GPU-mapped alias ranges, so an
alias crossing a GPU-map boundary cannot be silently omitted merely because
the whole view is not mapped.


## Shared backing-interval ownership model (first implementation)

`src/graphics/host_gpu/backingOwnership.h` now defines the common, resource-kind-neutral
ownership index. It deliberately does not replace the BufferCache or TextureCache
resource indexes. Those remain the authority for resolving a Guest VA to a concrete
Vulkan resource; the new index answers the separate question: which resource owns
these bytes in the common Guest backing?

The initial model records:

- backing offset and exact byte length (not a page-rounded VA range);
- resource kind (Buffer or Image), stable resource id and resource generation;
- for every claimed interval, the Guest VA corresponding to that interval's first
  backing byte. This mapping lives on the entry, not on the resource identity: one
  resource can cover disjoint backing allocations whose Guest VAs are unrelated;
- a claim id that changes on each new write claim;
- ownership state (`GpuOwned` or `Publishing`) and the producer/publication timeline tick.

Its transition contract is intentionally strict:

1. `Claim` is atomic across all requested intervals. It rejects the complete claim if
   any byte is owned by a different resource or if overlapping input ranges disagree
   about the Guest-VA-to-backing correspondence. Re-claims by the same resource receive
   a fresh claim id, so stale completions cannot clear a newer write. A rejected claim
   must prevent the caller from committing the GPU write; otherwise the registry would
   falsely report the previous owner as unique.
2. Guest VA correspondence is adjusted when a claim is clipped or split and is returned
   with every clipped query result. Adjacent entries merge only when both backing offsets
   and Guest VAs are contiguous.
3. `BeginPublication` retains ownership while a readback is in flight and records
   the timeline tick readers must wait for.
4. `CompletePublication` removes only the exact publishing claim. A newer claim by
   the same resource is unaffected. Partial publication is explicit:
   `BeginPublication(owner, claim, ranges, tick)` transitions only fully covered backing
   subranges to Publishing, and `CompletePublication(owner, claim, ranges)` retires
   only those published bytes. Both operations are atomic and reject ranges not wholly
   covered by the exact claim in the expected state. Unselected fragments retain their
   claim id, backing-to-Guest-VA correspondence and ownership state. This is required
   when a buffer drain publishes only a widened window or selected dirty ranges; the
   rest of the resource must remain GPU-owned.
   Partial publication is explicit: `BeginPublication(owner, claim, ranges, tick)`
   transitions only fully covered backing subranges to Publishing, and
   `CompletePublication(owner, claim, ranges)` retires only those published bytes.
   Both operations are atomic and reject ranges not wholly covered by the exact claim
   in the expected state. Unselected fragments retain their claim id, backing-to-Guest-VA
   correspondence and ownership state. This is required when a buffer drain publishes
   only a widened window or selected dirty ranges; the rest of the resource must remain
   GPU-owned.
5. `ReleaseResource` refuses retirement while any claim remains. Once successful,
   it permanently retires that exact SlotVector generation, and later delayed claims
   for the same generation are rejected. A reused slot index with a new generation is
   independent. Cache eviction cannot silently discard the only current copy.
6. `Query` returns clipped backing intervals, their corresponding Guest VAs, and a
   generation. The snapshot is
   metadata only: callers must release the registry lock before GPU waits or cache
   callbacks, then validate the generation before committing a transition.

This is the first shared data model, not yet the runtime authority. It is currently
a correctness-first vector implementation with O(number of owned intervals) mutation
and query cost. It must not be called from per-instruction or page-fault hot paths.
Before broad runtime use, measure real interval counts/churn and replace the scan with
an interval index if justified. Reusable per-thread query scratch and batched claims
are later optimizations; they do not change the ownership contract.

### Exact Guest-VA to backing translation

`Memory::QueryGuestBackingIntervals` is the strict translation primitive for future
ownership producers. It uses the alias snapshot but emits source-VA/backing interval pairs,
deduplicating repeated observations of the same source segment contributed by each alias.
Adjacent pieces are coalesced only when both the Guest VA and backing offsets are contiguous.
Different Guest VAs that map the same backing bytes deliberately remain separate.

The return value means **full source-range coverage**, not merely "some mapping found".
A stable source hole returns false with a nonzero map generation and retains the partial
intervals for diagnostics; an in-flight/unstable mapping snapshot returns false with
generation zero. A caller must never turn either result into an empty successful claim.
The helper preserves exact byte intervals and the virtual-view relationship; it does not round
to the page granularity used by the VA caches or collapse distinct aliases into one resource view.

Tests cover adjacent source mappings, alias multiplicity, exact backing offsets, stable
holes, and recovery after remapping. The helper is deliberately separate from resource
ownership: it does not infer a Buffer/Image owner or perform GPU synchronization.

### Shared renderer instance

The registry is now owned by `RenderContext` and injected by reference into both
`BufferCache` and `TextureCache`. The renderer constructor checks that both caches
hold the exact same instance. This avoids separate buffer/image ownership universes
and gives the next integration step one lifetime that outlives both caches.

This wiring alone does not populate claims or alter runtime decisions. Producer
integration must happen at the existing commit points, after the current cache-specific
overlap preservation has completed. In particular, a failed cross-kind claim must
not be ignored: it means the previous owner has to be resolved before the new GPU
write is allowed to proceed. Cache callbacks and GPU waits must remain outside the
registry lock.
 
### Integration sequence

- [x] Define exact backing intervals, resource identity, claim generations, publication
      state, conflict rejection, and lifetime guard.
- [x] Add unit-style coverage for clipped queries, cross-kind conflicts, publication,
      and resource retirement.
- [x] Give BufferCache and TextureCache access to one shared registry instance.
- [ ] Claim buffer ownership at the actual GPU-write commit point and image ownership
      at `CommitGpuWrite`, after resolving any prior owner.
- [ ] Retire ownership only after the corresponding backing publication completes.
- [ ] Route CPU read/write synchronization through the registry, resolving the owner
      by backing interval and then using its retained Guest VA/resource id.
- [ ] Add owner-generation and map-generation revalidation around waits; never hold
      registry, mapping, cache, or tracker locks across callbacks.
- [ ] Migrate alias-byte transfers and BDA writes into the same ownership ordering.

The first two checked items establish the model and its transition tests. They do not
yet change runtime ownership decisions. The existing VA-indexed caches and guarded
fallback remain active until each producer and retirement path is integrated; mixing
the new registry with only some write producers would create false-clean gaps and is
therefore explicitly not enabled yet.


### Guest-view correspondence refinement

The first registry prototype kept one Guest address on the resource identity. That is
not sufficient for a resource assembled from multiple backing intervals: there is no
general offset relationship between separate Guest mappings. The registry now stores
a `ClaimRange` (backing interval plus the Guest VA corresponding to its first byte)
and copies that correspondence into each entry. Query clipping and same-resource
claim splitting advance the Guest VA by the same byte delta. Normalization refuses
overlapping input ranges with inconsistent Guest mappings and only merges adjacent
ranges when both address spaces are contiguous.

The ownership unit test covers two disjoint backing intervals mapped at unrelated Guest
VAs and verifies that a clipped query preserves each mapping independently. This is
metadata groundwork only; no producer is allowed to ignore a rejected claim, and the
runtime caches still do not submit claims.


### Producer-path audit before runtime claims

The buffer producer audit confirms that a single hook in `ObtainWrittenBuffer` would be incomplete:

- `ObtainBufferNow(..., is_written=true)` is the whole-range writable-binding path.
- `ObtainWrittenBufferNow` is the narrowed writable-binding path. It registers each proven written subrange after synchronizing the binding.
- `ObtainWrittenEpoch` has a memoized hit path (`ApplyWrittenEpochHit`) that deliberately skips synchronization and image-overlap work when its recorded tracker signature proves those effects are unchanged. Any backing-owner integration must either include the backing-owner generation in that proof or disable the hit while backing ownership can change; adding claims only to the full path would silently miss writes on memo hits.
- `FillBuffer` may perform a direct CPU fill when no GPU-dirty bytes exist, or a GPU buffer fill after obtaining a writable destination.
- `TryWriteDataGpu` records a transfer update for ranges already GPU-dirty or awaiting backing publication.
- `CopyBuffer` and image-byte materialization/commit are additional transfer producers; they must be traced to the exact point where destination bytes become authoritative.
- BDA shader stores are a separate producer family. They are collected/settled through the BDA fault/write-log machinery and cannot be inferred from descriptor binding claims.

The texture audit confirms that `CommitGpuWrite` is a common image ownership transition, but not every call means the entire image was written. `WriteClaim` can carry exact byte ranges and a rectangle; `AliasBytesEnabled` maintains per-byte ownership, while the whole-image path has different semantics. The registry producer must therefore translate the actual claimed byte ranges, not blindly claim `image.info.data` for every call. Stencil associations and helper/copy paths also call the common commit routine and need their own stable image identity.

Both cache IDs are `Common::SlotId` values (index plus generation). The backing owner key must use both fields: index alone is unsafe after slot reuse. The Guest VA is not part of resource identity; it is retained per claimed interval as the readback view. A resource's cache lifetime must not end while its owner claims remain.

#### Required transition ordering

The current producer hooks run at different semantic points. In particular, buffer synchronization and image alias-byte disowning can themselves transfer or invalidate ownership. The central claim must not be published before those operations finish, nor may the actual GPU write be recorded before the prior backing owner has been resolved.

For every producer, the implementation must establish this sequence:

1. Determine the exact destination backing intervals and retain their source VA correspondence plus the Guest backing-map generation.
2. Snapshot overlapping central owners and release all registry/cache/mapping locks.
3. Resolve each previous owner through its concrete BufferId/ImageId and exact Guest VA range; wait for its publication without holding cache or mapping locks.
4. Revalidate both owner-registry and Guest backing-map generations. If either changed, restart or take the explicit safe fallback; never continue with a stale snapshot.
5. Establish the new claim before recording the GPU write. A rejected claim must stop that write from being recorded.
6. Retire only that exact claim after its backing publication has completed.
7. Prevent cache eviction/slot reuse while a claim is live.

The initial integration must account for the written-epoch memo, Fill/WRITE_DATA/copy paths, image partial-byte claims, stencil associations, and BDA stores. Until those producers and their bypasses are covered, the registry remains metadata-only and must not be advertised as the runtime source of truth.


### Shared owner handoff primitive

`BackingOwnership::ClaimWithHandoff` now provides the common, lock-safe transition primitive for a producer that wants to take backing bytes:

- It snapshots every conflicting claim under the registry mutex, then releases the mutex before invoking the resolver.
- The resolver receives the complete claim (all split fragments, stable resource generation, claim ID and publication tick), not just the overlapping slice. This is required because a claim may cover multiple disjoint backing intervals and may only be retired as one publication.
- Resolver callbacks may call back into the registry; the test does so with a nested query to prove the callback is not invoked under the registry lock.
- The resolver must complete the old claim's backing publication and retire that exact claim. If it refuses or cannot prove publication, the new claim is rejected.
- Any registry generation change invalidates the snapshot and restarts the handoff. After the retry budget, the new claim is rejected.
- The snapshot is revalidated after each resolver callback, not merely after the callback batch. A resolver may retire one owner and replace a different owner while it publishes; the next callback must therefore use a fresh claim id/resource generation rather than a stale entry copied before the first callback. A deterministic test replaces the second conflicting owner during the first callback and verifies that only the replacement is resolved.
- The final insertion still uses the registry's atomic overlap check. A racing producer therefore makes this call fail rather than allowing two owners to be represented as one.
- A false result is a hard precondition failure for the producer: it must not record the corresponding GPU write.

This is the shared transition contract, not yet a claim that every producer is wired to it. In particular, cache-specific resolvers still need to locate the exact BufferId/ImageId generation, schedule and wait for the corresponding readback, and only then complete the old claim. Producer integration remains gated on that concrete resolver and on mapping-generation revalidation; the metadata-only state must not be mistaken for authoritative runtime ownership.
