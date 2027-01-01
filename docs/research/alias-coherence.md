# Guest backing alias coherence

## Status

Research and implementation notes for the `research/memory-residency` branch.
This document records the correctness requirements, the runtime integration currently
present, known limitations, and the validation still required.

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

## Producer integration checkpoint (2026-12-30)

The shared ownership registry is now connected to these regular producer/consumer paths:

- Buffer writable acquisition paths reserve exact backing ranges, including the narrowed written
  ranges and the memoized written-epoch path. Claims activate after the corresponding producer
  bookkeeping is committed.
- Primary image writers reserve exact WriteClaim ranges for storage bindings, render targets,
  depth targets and explicit MarkGpuWritten paths. Stencil-associated images remain a separate
  gap.
- Cross-kind handoff resolves the previous owner outside the registry mutex. Readback publication
  is waited and the claim is retired only after the backing bytes are current. Alias snapshots are
  captured before waits and reused if a mapping transaction starts while the GPU command is in
  flight.
- Publishing any owner marks all known alias buffer views CPU-dirty and invalidates overlapping
  image cache bytes without preserving stale GPU data. Disjoint image-owned bytes remain owned.
- Image-to-buffer materialization and image byte-ownership takeover between image SlotId generations
  now transfer exact backing intervals after the GPU copy. Partial claims are split.
- CPU read/write faults and GPU unmap teardown enter the shared resolver; alias write watchers are
  maintained for both buffer and image resources. Mapping changes schedule watcher refresh, but
  the asynchronous refresh still has the documented first-write window.

Still not integrated into the authoritative registry:

1. BDA/address writes: PrepareBdaWrites and SettleBdaWrittenRange still settle through the
   legacy VA tracker. The write-set is known only after dispatch, so it needs a batch/pending-write
   protocol and exact post-dispatch takeover; a naive late ClaimWithHandoff would read back stale
   bytes over the BDA result.
2. Remaining image producers: direct clear/DCC materialization, depth-overlap replacement,
   stencil associations, helper copies and conversion paths need exact pre-command or explicit
   GPU-to-GPU transfer ownership.
3. Integration tests: current tests exercise the registry and mapping transaction primitives, not
   the complete renderer producer -> handoff -> alias CPU mutation -> next GPU use sequence.
4. Build/runtime validation: no build or runtime test has been executed in this environment. The
   branch must not be described as build-verified or test-ready yet.

Performance notes: registry interval operations remain vector-backed and O(number of live claims);
alias snapshots allocate vectors and scan mapped views. These are correctness-first paths outside
per-instruction access. Add interval indexes, reusable scratch storage and batched BDA reservations
only after profiling, preserving the no-callback-under-registry-lock rule.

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
   covered by the exact claim in the expected state; a duplicate full-publication
   start cannot retick a partially publishing claim. Unselected fragments retain their
   claim id, backing-to-Guest-VA correspondence and ownership state. This is required
   when a buffer drain publishes only a widened window or selected dirty ranges; the
   rest of the resource must remain GPU-owned.
5. `ReleaseResource` refuses retirement while any claim remains. Once successful,
   it permanently retires that exact SlotVector generation, and later delayed claims
   for the same generation are rejected. A reused slot index with a new generation is
   independent. Cache eviction cannot silently discard the only current copy.
6. `Query` returns clipped backing intervals, their corresponding Guest VAs, and a
   generation. The snapshot is
   metadata only: callers must release the registry lock before GPU waits or cache
   callbacks, then validate the generation before committing a transition.

The publication lifecycle is now represented in the shared model, including partial
readback completion and permanent retirement of a specific resource-slot generation.
`BufferCache::DeleteBuffer` (including the dirty-GC erase path) and
`TextureCache::DeleteImage` now refuse to erase a slot while the registry still names
that generation. This closes the resource-lifetime side of the contract; producer claims
and readback resolvers are still not wired, so these guards currently see no runtime claims.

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


## Producer integration checkpoint (2026-12-30)

This checkpoint records the state after the first shared-owner producer hooks. It is deliberately
not a completion claim: the central registry is now consulted by several normal producer paths,
but coverage and lifecycle validation are still incomplete.

### Implemented in the current branch

- Buffer writable bindings reserve a BackingOwnership claim before publishing GPU-dirty tracker
  state. Both whole-range and narrowed ObtainWrittenBufferNow paths are covered.
- ObtainWrittenEpoch memo hits also reserve ownership. This is important because the memo hit
  deliberately skips the full synchronization path; it must not bypass ownership changes.
- Buffer claims use the backing intervals corresponding to the exact Guest VA write ranges, then
  protect all currently known alias views in MemoryTracker.
- Image producer hooks reserve ownership before CommitGpuWrite for storage bindings, color
  targets, depth targets, and explicit MarkGpuWritten. Color-target scissor claims use the
  existing byte-range WriteClaim; an empty range creates no backing claim.
- A handoff resolves the previous buffer or image owner outside the registry mutex. Readback keeps
  the old claim live in Publishing until the corresponding backing publication has completed.
  Mapping correspondence is revalidated before the claim is retired.
- Once a buffer or image owner is published to Guest backing, every alias view is marked
  CPU-dirty in the buffer tracker (after its GPU-dirty state is released), and overlapping cached
  image views are marked CPU-dirty with only the published byte ranges disowned. This forces other
  buffer and image representations to refresh from the common backing copy before their next GPU
  use; clearing only the old owner's GPU-dirty bit was insufficient.
- Image-to-buffer alias materialization has a separate GPU-to-GPU ownership transfer: the
  backing interval and alias-view snapshot is taken before the copy is recorded, then after exact
  image bytes are copied into the destination buffer the registry atomically moves those intervals
  from the image SlotId generation to the buffer SlotId generation. Partial source claims are split,
  so untouched image-owned bytes remain with the image. If the mapping is already unstable before
  the copy, materialization is skipped and the image remains owner. This is not a Guest-backing
  publication.
- Image-to-image alias copies that transfer byte ownership through TakeOverOwnedBytes now
  perform the same exact registry transfer between image SlotId generations. The transfer uses the
  Guest VA overlap ranges already selected by the image byte-ownership model; if a mapping
  transaction is already unstable, the source retains ownership and the copy remains a secondary
  representation. Copies whose source ownership is not represented by those ranges remain an open
  audit item.
- Buffer and image cache slots attempt to publish outstanding claims before their SlotVector
  generation is released.
- CPU read/write faults query the central owner registry before taking the old VA-indexed fallback.
  CPU writes mark all known alias views CPU-dirty and invalidate image cache views by their
  corresponding Guest VAs.
- Buffer and image resources retain page-watcher registrations for the aliases known when their
  tracking state is updated. The watcher lists are generation-tagged to avoid rescanning unchanged
  mappings.

### Known coverage gaps

The registry is not yet authoritative for every producer. In particular, audit and integrate these
families before describing the normal path as complete:

1. FillBuffer, TryWriteDataGpu, and CopyBuffer route through ObtainBuffer and its backing claim
   hook. Image-to-buffer materialization now transfers exact backing ownership after its GPU copy.
   These call paths still need producer-level integration tests and scheduler-order verification.
2. Texture producers outside the four hooks above: alias materialization/copy paths, stencil
   associations, helper-generated writes, and any direct image upload/clear paths that can leave
   the Guest backing newer than the registry says.
3. BDA shader stores and other address-based shader writes. They are not covered by descriptor
   claims and need their own producer boundary tied to the existing BDA write-set/settle logic.
4. Mapping lifecycle: the first post-transaction refresh hook is now wired. The outermost
   MappingTransaction publishes its even generation and queues an asynchronous GPU-thread refresh
   through RenderContext; the mapping writer never waits for the GPU lane. The queued work retries
   at the tail if another transaction is still odd, refreshes buffer and currently tracked image
   alias watchers, and requeues if the generation changes during the scan. This closes the missing
   caller identified in the first checkpoint, but still needs race/lifetime tests. This is an
   eventual refresh, not a synchronous guarantee that a guest CPU write cannot occur through a newly
   created alias before the queued GPU task runs. That first-write window must be exercised; if it
   is observable, the design needs a preinstalled write-protection handshake rather than relying on
   queue latency. If the GPU command lane is stopping or rejects the work, refresh is skipped and
   the legacy fallback remains.
5. The current alias watcher tracking is per resource and uses vectors/maps. It is not a hot-path
   index, but registration/remap churn and large fan-out need measurement before expanding it.

### Mapping watcher refresh implementation

- GuestBackingStore notifies the renderer only when the outermost mapping transaction has
  published its even generation and cleared its thread-local transaction owner.
- The notification is asynchronous and coalesced by RenderContext. It does not synchronously
  wait for the GPU thread while the mapping writer may be holding the transaction mutex.
- The GPU-thread task checks for an even generation, refreshes BufferCache aliases and tracked
  TextureCache aliases, then compares the generation again. A changed/odd generation schedules
  another pass at the queue tail.
- Buffer aliases are refreshed from the cache's registered buffer set. Image aliases are refreshed
  only for registered images whose page tracking is active; untracked images must not acquire page
  watchers merely because a mapping changed.
- This is a correctness mechanism, not a hot-path scan: it runs after map/unmap transactions, not
  per access. The current scans and per-resource vectors still need profiling under remap churn.

### Correctness checks still required

- Prove that every producer reserves before recording the write, and that a rejected claim prevents
  the command from being recorded (not merely that a later cache update fails).
- Verify the scheduler ordering for current-command-buffer writes, side readbacks, image downloads,
  and publication ticks. A claim must remain authoritative until the newest bytes are actually in
  Guest backing.
- Exercise same-resource overlapping writes, partial image claims, multi-owner handoff, failed
  readback rollback, resource deletion, partial unmap/remap, and mapping-generation changes while
  a handoff waits.
- Verify that all alias watchers are removed exactly once on untrack, resource deletion, and map
  replacement. Watcher changes must not be made while holding a lock that can be needed by the
  GPU command lane.
- Recheck lock order for BufferCache -> TextureCache and TextureCache -> BufferCache paths. In
  particular, resolver callbacks must not reacquire a cache lock already held by the producer.
- Add tests for producer integration itself, including image-to-buffer partial transfers. The
  ownership unit tests prove the registry transfer primitive but not the renderer call sites or
  command scheduling.

### Next implementation order

1. Trace the remaining texture producers (alias materialization/copy, stencil associations, helper
   writes and direct upload/clear paths) and add exact ownership transitions.
2. Make BDA/address writes participate in the same owner transfer protocol. The BDA write-set is
   page-granular, so reserve/transfer in batches rather than once per store.
3. Add producer-level integration tests for writable bindings, image-to-buffer transfer, BDA,
   fault -> handoff -> CPU mutation -> next GPU read, remap and eviction.
4. Build and run the focused memory/renderer tests, then the full target build. Until those checks
   are available, this branch must be treated as unverified.

### Performance notes

- The registry currently uses a vector of exact intervals and ClaimWithHandoff snapshots
  conflicting claims. Keep this out of per-instruction shader paths; BDA needs batched write-set
  reservations rather than one claim per store.
- Reuse per-thread/per-cache scratch storage for alias and claim snapshots only after ownership
  correctness is covered by tests. A backing-interval index and generation-keyed alias cache are
  likely next steps if profiling shows registry scans or map queries are material.
- Never call Vulkan memory-budget queries, wait for the GPU, or invoke cache callbacks while
  holding the backing-map or ownership-registry mutex.



### Implementation progress

The first runtime slice is now on `research/memory-residency`:

- Writable descriptor claims are established before BDA batch preparation, so already-owned descriptor ranges are not replaced by a new Reserved claim.
- Remaining cache-backed ranges are reserved before dispatch. Previous backing owners are handed off first; all Guest-VA aliases of each pending reservation are write-protected.
- After the written-page bitmap is collected, only the exact written backing intervals become GPU-owned. Untouched intervals are cancelled and only their alias protection is released.
- The BDA store-log path checks the common backing registry as well as VA-local dirty/publication state before writing directly to guest backing.
- Alias mappings are revalidated before protection and before activation. A backing interval represented by multiple live cache buffers is currently excluded from the new batch path and remains on the legacy path; safely retargeting such a pending reservation to the actual post-dispatch producer is still open work.

The new registry transition unit test is registered in CMake/CTest. A runtime build, test execution and end-to-end BDA alias test have not yet been run; this implementation slice must not be treated as fully validated.

## BDA batch ownership handoff design (2026-12-30)

This section records the original design gap before the runtime follow-up below.
The BDA path initially settled only through the legacy VA tracker; the later
implementation now reserves unambiguous candidates and uses a saved alias snapshot
plus exact post-dispatch producer claims for ambiguous candidates. The original
protocol rationale remains useful, but the current behavior and remaining limits
are summarized in the Runtime follow-up section at the end of this document.

### Required protocol

BDA needs a batch reservation whose lifetime spans the dispatch:

1. Before recording the dispatch, enumerate the BDA-addressable cache-buffer pages
   and snapshot their backing intervals, alias views, buffer SlotId generations and
   mapping generation. The reservation granularity may be the BDA page (16 KiB),
   because the hardware write bitmap reports pages, not byte ranges.
2. Resolve every conflicting backing owner before the dispatch can execute. Use the
   normal owner resolver and its lock-free callback discipline. A failed or unstable
   reservation must prevent the BDA-writing dispatch from being recorded, or route
   through an explicit legacy fallback that cannot overwrite a live owner.
3. Publish a distinct pending-BDA state and protect every alias view before dispatch.
   A CPU write fault arriving while the dispatch is pending must wait/retry behind the
   GPU command lane; it must not treat a pending reservation as either clean backing
   or a completed GPU publication. The existing generic Reserved state is not enough
   unless the fault resolver explicitly recognizes and defers this batch state.
4. After the dispatch has completed, collect the written-page bitmap. For each batch
   reservation, promote only the actually written page intervals to GPU ownership and
   cancel the untouched intervals. Bitmap overflow promotes every candidate page.
   Partial activation/cancellation must preserve exact backing-to-Guest-VA correspondence
   and must be atomic for the batch.
5. Apply the existing buffer content revision, dirty-range, image invalidation and
   alias CPU-dirty publication effects only to the promoted intervals. Keep each active
   claim until its normal backing publication completes.
6. Retire the batch token only after all promoted claims are active and all untouched
   reservations are cancelled. On any failure, retain a fail-closed pending state or
   perform a proven rollback; never silently drop a reservation while the dispatch may
   still have written.

The store-log path for addresses without a cache buffer remains a separate direct-backing
producer. Its pre-write conflict checks must eventually query the central owner registry
by backing interval as well as the legacy VA tracker; otherwise an alias owner registered
through another VA can be missed. The store log's dword masks and ordering must remain
intact when those checks are added.

### Implementation prerequisites

- Add batch-aware partial transitions to `BackingOwnership`: activate selected
  subranges of a Reserved claim and cancel the complementary subranges, preserving
  claim IDs and Guest VA correspondence on every fragment. The operations must reject
  incomplete coverage, unexpected states and stale batch generations.
- Add a pending-BDA resolver contract so CPU faults cannot fall through to ordinary
  readback while the dispatch is in flight. It must not synchronously make the mapping
  writer wait for the GPU thread.
- Split backing-claim preparation from alias tracker protection in `BufferCache`.
  The ordinary `ClaimBackingWrite` helper currently protects aliases immediately; that
  side effect cannot be applied to unused BDA pages unless the matching tracker state
  is later removed safely.
- Keep cache locks out of owner handoff callbacks. In particular, collect candidate
  BufferIds and image-overlap work under their respective locks, release them, then
  resolve/prepare the batch.
- Tie every reservation to the exact BufferId generation and backing-map snapshot.
  Resource eviction, remap/unmap, dispatch failure and shutdown must either drain or
  cancel the batch before the resource generation can be retired.

### Required tests before enabling the path

- A previous image owner is published before a BDA dispatch, and its bytes are not
  published again over the BDA result afterward.
- A previous buffer owner is handed off before dispatch; same-resource prior claims
  remain ordered on the command timeline.
- A CPU write through a second alias while the BDA dispatch is pending cannot pass
  the pending reservation or deadlock the GPU command lane.
- Written and untouched pages in one reservation split correctly; partial aliases
  retain the correct Guest VA correspondence.
- Bitmap overflow promotes every candidate page; dropped store-log entries do not
  alter cache-buffer ownership.
- Dispatch cancellation/failure, mapping-generation changes, cache eviction and
  slot-generation reuse cannot leave orphaned Reserved claims.
- The resulting bytes and registry/tracker state agree across BDA write -> alias CPU
  read/write -> next buffer/image GPU use.

### Runtime rollback switch

The current implementation exposes `KYTY_BACKING_COHERENCE` (startup-only, default
on). Setting it to `0` disables the shared-backing registry handoffs, alias watcher
refresh, alias-aware read resolution, image-to-buffer ownership transfer, BDA batch
claims and store-log registry conflict checks. The existing VA-local tracking and
readback paths remain active. This is a diagnostic rollback switch, not a correctness
fallback for aliasing workloads: with it disabled, cross-VA coherence is intentionally
not provided.

The switch is separate from `KYTY_BDA_WRITES`, which controls the BDA write tracking
mechanism itself. It is startup-only because changing ownership mode while claims are live
would strand them. No emulator build or runtime A/B test has yet validated this switch.

### Runtime follow-up: mapping contention and ambiguous BDA aliases

The earlier BDA limitation above is superseded by the current implementation:

- A BDA candidate represented by multiple live cache buffers is no longer silently
  skipped. The command lane first publishes any older owner, uploads the resulting
  common backing bytes into the candidate buffer, snapshots and protects every alias,
  then waits for the written-page bitmap. At settle, only the actual written Guest-VA
  producer receives a new GPU-owned claim. The claim is installed directly rather than
  through `ClaimBackingWrite`, because its CPU-dirty upload would overwrite the new BDA
  output.
- Cancellation of an untouched alias candidate can overlap a different candidate that
  was written. The settle therefore reapplies protection for all activated alias slices
  after processing every cancellation.
- If one dispatch writes through two different cached VA representations of the same
  backing bytes, the second conflicting producer claim is rejected. The write bitmap
  has no store ordering, so this implementation deliberately fails closed rather than
  guessing which representation contains the final bytes. A batch-wide multi-producer
  merge/retarget protocol remains open.
- `ResolveBackingForRead` reports retryable mapping contention separately. A
  guest-thread fault returns from its synchronous GPU callback before retrying, allowing
  a mapping writer to use the command lane. Before sending that callback, the fault
  thread checks tracker GPU ownership and the backing registry; a clean page with an
  empty registry skips the extra command-lane handoff. The GPU thread never spins or
  waits for an odd mapping generation, but its own fault path does not yet have a
  general deferred-instruction replay mechanism: mapped faults leave the owner-resolution
  loop for the VA-local fallback, while an unmapped alias fault is rejected. This
  GPU-thread contention case still needs a reachability audit and a deliberate retry/
  deferral design. Producer-side BDA claim preparation likewise fails closed when its
  mapping snapshot is unavailable; it is not yet a resumable deferred producer queue.
  The BDA preparation path currently treats this case as a fatal fail-closed condition,
  not a recoverable retry.
- BDA store-log dwords whose backing overlaps any live registry owner, pending publication,
  or GPU-dirty alias are refused and counted as dropped. This avoids a stale direct backing
  write, but it does not yet merge those logged dwords into the cache-backed pending BDA
  producer. That is a known correctness/coverage gap for store-log writes through aliases.
- `KYTY_BACKING_COHERENCE=0` is a startup-only diagnostic rollback to VA-local
  tracking. It must not be changed while the process has live backing claims.

The >8-owner handoff regression test and a 1,024-fragment disjoint-claim lookup/handoff
test are now in `BackingOwnershipTests.cpp`. The ambiguous BDA alias behavior still
lacks a producer-level end-to-end test. No build, CTest run, or emulator runtime
validation has been performed for these changes.

### BDA alias preflight: exact backing-overlap check (2027-01-01)

The fail-closed BDA preflight now distinguishes a virtual-address overlap from
an actual shared-backing overlap. For each alias view of a candidate interval it
intersects the view with every other live cache buffer, translates that exact
intersection with `QueryGuestBackingIntervals`, and compares the resulting
backing-offset intervals against the alias's backing interval.

This avoids rejecting a candidate merely because another buffer's Guest-VA
reservation covers the same virtual range while resolving to a different
backing object (or to a stable unmapped hole). It does **not** make shared BDA
backing safe: when two live cache buffers resolve overlapping bytes to the same
backing offsets, preparation still fails before dispatch. A zero or mismatched
mapping generation also remains fail-closed; an unstable snapshot must never be
treated as proof that no alias exists.

The distinction matters because the BDA page table still contains each buffer's
own Vulkan device address, and `SettleBdaWrittenRange` still resolves the
written bitmap by Guest VA. Removing the guard without changing both paths
would allow two divergent GPU copies and would settle only whichever VA the
bitmap reports. The next implementation step is therefore not to relax this
check: it is to establish a canonical page-to-device-address mapping and
translate written-page ranges to that same canonical producer before pending
ownership activation and settle.

Validation status: source-level change only. No build, unit-test, or emulator
runtime result is claimed for this refinement.

### Interval lookup optimization

The runtime now keeps a lazy backing-offset index beside the Guest-VA mapping table.
It is rebuilt under the shared mapping lock and tagged with the committed mapping
generation. Entries are sorted by backing offset and indexed by an augmented
segment tree of maximum interval ends. An alias query prunes subtrees that cannot
overlap and visits only candidate intervals, even when an early long mapping overlaps
many later but expired intervals. The rebuild also records a per-mapping alias flag;
ordinary non-aliased mappings return their source view directly without traversing the
tree. Concurrent readers share the immutable index lock; only the first reader after a
mapping change takes the rebuild lock. The index is invalidated implicitly by the
generation change; mapping transactions remain the source of truth.

The ownership registry still stores disjoint, offset-sorted fragments in its vector.
Hot range queries and claim-conflict probes now use strict upper-bound searches instead
of scanning all fragments. Handoff conflict discovery probes only overlapping intervals,
deduplicates exact owner-generation/claim-ID keys, and collects each complete claim
once. Partial publication validation uses interval lookup, and splitting visits only
the requested ranges within each matching fragment.

The write-side registry mutations are not fully indexed yet: Claim still rebuilds and
sorts the fragment vector, while owner-wide state transitions scan for that owner's
fragments. Replacing the vector with an offset-ordered interval map (plus a claim index)
remains a worthwhile next step; it should be done with invariant-focused tests rather
than presented as solved by the current lookup changes.

These are structural complexity improvements, not measured FPS claims. The mapping
index is exercised by the existing alias-query test across map, unmap, and remap
generation changes. No runtime benchmark or build has yet validated the change.
## Research follow-up: remaining texture producers (2027-01-01)

The BDA canonical-page implementation has progressed beyond the earlier limitations
recorded above. The current branch now builds a generation-tagged canonical Guest-VA
page map for full-page backing aliases, writes alias BDA table entries in batches,
and translates candidate, written-bitmap, mapped-range, and CPU dirty-log pages
through the canonical map. Multiple complete registered buffer views are supported
when they resolve to the same backing pages. Partial, unaligned, conflicting, or
unstable mappings remain fail-closed. This supersedes the older statements above
that page-table canonicalization and multi-buffer alias handling were still
unimplemented; the original design rationale and unresolved multi-producer/store-log
limitations remain relevant.

### Source audit: texture write entry points

The current TextureCache audit identifies these producer families:

- **Explicit render/storage writes:** MarkGpuWritten calls ClaimImageBackingWrite
  before the caller records the write, then commits and activates the claim. This
  is the established pattern to preserve.
- **Generic image clears:** ClearImage performs native transfer clears or attachment
  clears and ends in CommitGpuWrite. The current function does not visibly reserve/
  activate a backing-ownership claim around the clear itself. Its callers include
  DCC/CMASK materialization and other helper paths, so the claim must be placed at
  the common clear boundary rather than patched caller by caller.
- **Image copies:** CopyImage performs direct, reinterpret, conversion, or via-buffer
  copies. When the source is GPU-modified it transfers image ownership with
  TakeOverOwnedBytes; this path needs a call-site audit to prove that destination
  reservations happen before the copy and every source transition is represented.
  CopyImageMip is a separate partial-subresource path and must be checked independently.
- **Depth reinterpretation:** the multisample depth-overlap path calls CommitGpuWrite
  after ReinterpretColorAsMsDepth, with a partial-range WriteClaim where applicable.
  This audit has not yet established that the claim was reserved before the blit.
- **Stencil associations:** the stencil plane is represented by an associated image
  record sharing the native depth image. CommitGpuWrite on that record deliberately
  bypasses ordinary image claims (depth_id is set). The association therefore needs
  an explicit ownership model for its backing range; treating the whole depth image
  as the stencil producer would be incorrect.
- **Uploads and materialization:** UploadImage is primarily a guest-to-GPU transfer
  and must not be mistaken for a GPU-to-backing producer. GPU-side DCC/CMASK
  materialization can modify image data and/or metadata through ClearImage,
  FillBuffer, and direct WriteBacking calls. Resource-data writes require image
  ownership; metadata writes require the buffer/metadata producer path.

### First implementation target

Start at ClearImage, because it is a shared boundary for several GPU image writers
and currently commits GPU-modified state without an obvious adjacent backing-claim
activation. Before changing it, verify the full call graph and subresource semantics:

1. Determine whether each clear writes the full guest backing range or only a subset.
   A whole-image claim is valid only when untouched subresources are already current
   in the destination image (or have first been initialized).
2. Keep depth and stencil ownership separate where their guest backing ranges differ,
   even though they share a native Vulkan image.
3. Ensure claim reservation/handoff happens before the clear is recorded and
   activation happens only after the clear command is successfully recorded.
4. Keep callbacks outside cache locks according to the existing resolver contract;
   do not introduce a BufferCache/TextureCache lock inversion.
5. Add focused tests for full and partial clears, DCC/CMASK callers, stencil
   associations, and failed/rejected clear shapes.

Do not add a blanket claim to ClearImage until these conditions are proven.
The immediate research task is to trace every caller, determine which image slot
owns the guest bytes for each aspect, and map each call to the existing
ClaimImageBackingWrite / CommitGpuWrite / ActivateImageBackingWrite protocol.

### Build gate

The latest Windows CI run successfully completed CMake configuration and entered
the Build step. Compilation and tests have not yet been confirmed. No local or
runtime test result is claimed here. The first user-testable artifact remains a
successful emulator build; producer integration tests and runtime alias tests
follow that build gate.
### ClearImage call-graph trace (first research pass)

Call-site inspection confirms the common clear boundary is reached from:

- DCC known-fill materialization (ClearImage at textureCache.cpp around line 3625),
  once per selected layer; a subsequent FillBuffer expands the metadata key.
- DCC CPU fallback (around line 3844), once per selected slice; metadata is
  separately consumed and written to Guest backing.
- CMASK fast-clear fallback (around line 4002), once per selected slice; a
  subsequent FillBuffer expands the CMASK bytes.
- CMASK readback fallback (around line 4086), once per selected slice, after
  the metadata was read back and proven to be a clear.
- ClearImageFromBuffer (around line 5447), which selects a cached image and
  clears a requested aspect/subresource range in response to a guest fill.

Within ClearImage, invalid range/format shapes are rejected before state changes.
Then the image is made fully resident. A partial-subresource clear initializes
guest-owned/buffer-modified contents first, which is an important precondition for
a later whole-resource ownership claim. The actual clear is recorded either as an
attachment clear or a transfer clear; both paths call CommitGpuWrite(image).
Neither path currently calls ClaimImageBackingWrite or ActivateImageBackingWrite.

Depth/stencil is a separate hazard: a stencil clear may create/refresh a stencil
association, and the full-subresource branch currently calls CommitGpuWrite on the
associated record before recording the native depth/stencil clear. ClearImageFromBuffer
also commits the stencil association after ClearImage returns. Since associated
records have depth_id set, ClaimImageBackingWrite intentionally bypasses them. Any
fix must claim the actual guest stencil interval through a suitable owner identity,
not accidentally claim the full depth allocation.

Initial conclusion: ClearImage is a genuine missing common claim boundary, but a
single unconditional full-image claim is not yet proven correct. The safe next patch
must establish whether partial depth/stencil views have current untouched bytes and
whether the clear's resource range corresponds exactly to the image's guest backing
range. In particular, do not move the existing stencil CommitGpuWrite blindly: its
current pre-clear timing is suspicious and should be reconciled with the actual
recorded aspect and scheduler ordering. The next code change should be narrowly
scoped to color-only clears first, unless the call-site audit proves a shared
depth/stencil reservation contract.
### External reference check

- Khronos Vulkan Guide, Buffer Device Address: https://docs.vulkan.org/guide/latest/buffer_device_address.html
  describes BDA as shader-visible device virtual addresses and the requirements for
  creating addressable buffers. Vulkan 1.3 makes the core feature available, but this
  does not define the emulator's Guest-VA-to-backing alias policy.
- Khronos Vulkan Guide, BDA alignment:
  https://docs.vulkan.org/guide/latest/buffer_device_address_alignment.html
  states that SPIR-V PhysicalStorageBuffer accesses carry an Aligned operand; the
  declared alignment is a promise that the runtime pointer must satisfy. The guest
  alias canonicalization must therefore preserve the actual byte offset and may not
  invent a more strongly aligned address.
- Vulkan specification, Memory Aliasing:
  https://docs.vulkan.org/spec/latest/chapters/resources.html#memory-aliasing
  concerns overlapping VkDeviceMemory ranges bound to Vulkan resources. That is a
  different layer from multiple Guest virtual mappings of the same host backing
  object. The emulator's ownership registry must model the latter explicitly; Vulkan's
  resource-alias rules do not provide that coherence automatically.
### First implementation slice: color ClearImage producer

Implemented in textureCache.cpp: color-only ClearImage calls now reserve the image's
full Guest backing ownership through ClaimImageBackingWrite before recording either
the attachment clear or transfer clear. After the clear command is recorded and
CommitGpuWrite updates the image cache state, ActivateImageBackingWrite activates
the reservation. A failed claim rejects the optimized clear before the clear command
is recorded, allowing the caller's existing fallback to execute.

The claim intentionally covers the image's complete backing range, matching the
existing whole-image CommitGpuWrite semantics. For partial subresource clears,
ClearImage already requires full residency and initializes guest-owned contents
before the clear; this preserves untouched mip/layer contents before transferring
whole-image ownership.

This first slice is deliberately limited to color aspect clears. Depth/stencil is
not silently treated as color: the associated stencil record has a distinct guest
backing interval and ClaimImageBackingWrite intentionally bypasses records with
depth_id. Depth-only and combined depth/stencil clears remain open until the depth
and stencil backing claims can be represented and activated independently. The
existing stencil companion state transition also needs a dedicated ordering review.

Validation status: source-level integration committed; compile and tests are pending
the current Windows CI run. No runtime test has been performed.


### Depth clear ownership integration (2027-01-01)

Depth-only `ClearImage` requests now reserve the depth image's Guest backing range
with `ClaimImageBackingWrite` before recording either the attachment or transfer
clear. After the native clear is recorded, the existing `CommitGpuWrite` updates
image state and `ActivateImageBackingWrite` activates the reservation. A failed
reservation rejects the optimized clear before the GPU clear is recorded, preserving
the caller's existing fallback.

The claim is whole-image, matching the current whole-image `CommitGpuWrite`
semantics. As with color, partial mip/layer clears first make the full image resident
and initialize guest-owned contents, so untouched subresources are not discarded.
This integration is deliberately restricted to an exact depth-aspect request.
A combined depth+stencil request is not treated as a depth-only producer.

Stencil remains unresolved and is not claimed by this patch. `AssociateStencil`
creates or reparents a distinct image slot whose `info.data` is the stencil Guest
range, while `depth_id` marks it as an associated record. The ordinary claim helper
currently bypasses such records, and `ResolveImageBackingOwnerLocked` also rejects
them. In addition, the full-subresource clear path currently calls
`CommitGpuWrite` on the stencil record before the native depth/stencil clear is
recorded; `ClearImageFromBuffer` performs another stencil-record commit after
`ClearImage` returns. A correct stencil implementation must reserve that exact
stencil backing range under a stable owner identity, resolve prior owners without
requiring a standalone native image, and move activation after the actual clear.
It must also account for an associated record being reparented or retired while
claims are live. No blanket depth-allocation claim is valid for this separate plane.

Validation status: source-level change committed; compile and tests remain subject
to the current Windows CI run. GPU runtime coverage is not available in that workflow.


### Stencil clear commit ordering (2027-01-01)

The stencil association's GPU-written state is no longer committed before a
depth/stencil clear command. `ClearImage` now keeps the associated stencil slot
identity through command recording and calls `CommitGpuWrite` for that slot only
after the attachment clear or transfer clear has been recorded. The partial
subresource path still refreshes the stencil slot before the clear, and the full
subresource path still tracks it before the clear; neither path marks it GPU-written
until the command exists.

This corrects the producer ordering, but it does **not** yet establish independent
stencil backing ownership. `ClaimImageBackingWrite` intentionally bypasses records
with `depth_id`, while `DownloadImageMemory` rejects those records and reads back
only the parent depth image's `info.data` range. The stencil record's `info.data`
is a separate Guest range. Therefore a stencil claim cannot safely reuse the
parent image's current publication path: it needs a readback/publication operation
that extracts the stencil aspect from the parent's native image and writes exactly
the associated record's Guest range, with mapping-generation and pending-writeback
protection. Reparenting/retirement of the association must also be coordinated with
any live claim. Until that exists, stencil remains on its legacy ownership path;
no independent claim is advertised as implemented.

Validation: source-level ordering fix committed. The Windows CI run for the prior
depth-clear commit had configured successfully and entered Build; its final result
was not yet available when this follow-up push was made. The new push starts a
fresh CI run. GPU runtime coverage remains outside the current Windows workflow.


### Independent stencil backing ownership and readback (2027-01-01)

Stencil plane ownership now uses the associated stencil slot as its resource identity
and claims exactly that slot's separate `info.data` Guest range. Depth and stencil
are independent claims; a combined depth/stencil clear reserves both ranges before
recording the clear and activates both only after the native command is recorded.
The `MarkGpuWritten` producer also reserves and activates the stencil plane
separately. The redundant post-`ClearImage` stencil commit in
`ClearImageFromBuffer` was removed because the common clear path now owns that
transition.

The readback path mirrors the established stencil upload layout: it reads the native
Vulkan stencil aspect from the parent depth/stencil image, applies the same
one-byte-per-texel Guest layout, depth pitch, subresource layer offset, and depth
tiling metadata, then publishes only the associated stencil Guest range. It uses
the same backing-publication tick and pending-writeback guard as ordinary image
readback, so CPU writes racing the deferred write-back are preserved. Unsupported
compressed or multisampled stencil layouts remain on the pre-existing fallback and
do not create a backing claim.

A stencil owner handoff now resolves through its associated depth image while the
association is live. Before an association is reparented, all of its outstanding
claims are published through the old parent; deleting an association already runs
the common owner-retirement path, which now understands stencil records. This keeps
the claim's resource identity stable without retiring a slot that may be reused.

Validation status: source integration is committed in the working branch. The
available Windows CI run was cancelled by subsequent pushes before reaching
checkout/build, and the newest commit currently has no associated workflow run.
No successful compile or GPU runtime test is claimed. In particular, the Vulkan
stencil-aspect readback and tiled Guest byte layout still require runtime validation.


### Guest backing alias query regression follow-up (2027-01-01)

The Windows virtual-memory allocation matrix exposed a regression in the backing-offset alias query: a whole-range query over a two-page source with a one-page partial alias did not return the expected three clipped views. The implementation was corrected in two stages: first, the source view itself is partitioned at every alias boundary; second, the derived tree/flag metadata was removed and the query now scans a generation-tagged, backing-offset-sorted mapping snapshot. If the index mutex is contended, the query falls back to a scan of the already shared-locked mapping table rather than blocking the GPU thread. Mapping-generation checks remain fail-closed.

The regression fixture's mapping arguments were also audited. The source maps backing [physical, physical + 2P), while the alias maps [physical + P, physical + 3P). Consequently the complete source translation is one merged interval beginning at physical, and the second source page begins at physical + P. The test's previous expectations were shifted by one page; those assertions now match the mapping arguments. This is a test correction, distinct from the alias-partitioning implementation fix.

The latest branch head is f04b78f. Its Windows workflow run is still in progress; no successful build or CTest result is claimed yet. The regression should be considered resolved only after that run passes the virtual-memory allocation matrix.


### Current implementation and validation snapshot (2027-01-01)

This section supersedes earlier implementation snapshots in this file where they
describe the alias index as a tree, omit stencil ownership, or describe the query
regression as still awaiting the offset-test correction. The acceptance checklist in
[backing-coherence-exit-checklist.md](backing-coherence-exit-checklist.md) is the
authoritative current status ledger.

- **Alias query:** `GuestBackingStore::QueryAliases` partitions every source backing
  interval at all overlapping mapping boundaries, emits clipped source/alias pairs,
  and sorts the result deterministically. The current derived index is a sorted vector
  of mapping entries, not an interval tree. The query validates the even mapping
  generation before and after the snapshot, uses non-blocking mapping/index locks on
  the GPU path, and falls back to a linear scan of the stable shared-locked mapping
  table if only the derived-index mutex is contended.
- **Mapping transactions:** the outer map/unmap operation gates command-stream
  admission, drains already-admitted GPU work, and retains the gate through commit,
  rollback, remapped-view resynchronization, and even-generation publication. Service
  commands needed to finish the drain remain admissible. A GPU-thread-initiated
  mapping skips waiting for itself. The deterministic admission-vs-map race test and
  end-to-end rerun are still validation requirements.
- **BDA alias writes:** fully mapped, page-aligned aliases are canonicalized in the
  BDA page table so different Guest VAs address the same GPU bytes. The write bitmap
  is translated through the alias-to-canonical map before ownership settlement;
  claims are made for the actual written backing pages and alias views remain
  protected. The integration test `CheckBdaWritesSettle` covers a store and ordered
  atomics through two aliases in one dispatch, but still requires execution on a
  supported Vulkan device.
- **BDA store log:** stable previous owners are published before applying logged
  stores, and all mapped views are invalidated/marked CPU-modified afterward.
  Unresolved owners, mapping contention, pending publications, and overflow fail
  closed. A lossless ordered retry queue is not implemented; refused records can
  still stop execution rather than being replayed.
- **Image ownership:** color, depth, and stencil clear/write ownership are now
  tracked independently. Stencil uses its associated slot as the stable owner and
  claims its separate Guest range. Stencil readback extracts the native Vulkan
  stencil aspect from the parent depth/stencil image and publishes only the
  associated stencil range, with the same pending-writeback protection used by
  ordinary image readback. Unsupported compressed/multisampled layouts retain the
  existing fallback and do not claim independent ownership.
- **Validation boundary:** source integration and focused tests exist, but Windows
  build/CTest and Vulkan runtime execution are separate gates. In particular, the
  current workflow does not execute GPU runtime tests. Do not describe the stencil
  transfer layout or BDA multi-alias dispatch as runtime-validated until tested on
  a supported Vulkan device.
