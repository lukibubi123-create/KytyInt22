# Backing-coherence exit checklist

This is the current acceptance checklist for closing the experimental shared-backing
coherence work before starting performance optimization. It supersedes older status
snapshots in `alias-coherence.md` where those snapshots describe earlier implementations.
Historical design notes remain useful, but they are not current completion evidence.

## Current state

The shared ownership registry, mapping-alias index, CPU-side handoff path, BDA
reservation/settle path, and startup rollback switch are integrated. The registry has
unit coverage for partial claim transitions, multi-owner handoff, and large disjoint
claim sets. These changes have **not** yet been established as runtime-safe by a
successful build plus end-to-end emulator tests.

## Implemented work inventory (source and commit-history audit)

The following items are already present in the current source tree. They are not new
work items merely because the end-to-end validation gate is still open. "Implemented"
here describes source integration; it does not imply a successful build or runtime proof.

### Shared ownership model and handoff

- `BackingOwnership` is a resource-kind-neutral backing-byte registry. Entries carry
  backing intervals, corresponding Guest VAs, resource SlotVector generation, claim ID,
  timeline tick, and Reserved / GpuOwned / Publishing state.
- Claims are all-or-nothing and reject conflicting live owners. Same-resource replacement
  gets a new claim ID so stale completions cannot retire newer writes.
- Partial publication, cancellation, splitting, transfer, and retirement preserve the
  Guest-VA correspondence of each backing fragment.
- `ClaimWithHandoff` resolves previous owners outside the registry mutex and rejects
  resolvers that report success without making progress. Multi-owner handoff is supported;
  regression coverage includes more than eight owners and large disjoint fragment sets.
- The registry is owned by `RenderContext` and shared by buffer and texture caches.
  Cache-slot retirement attempts to publish outstanding claims before SlotVector generation
  reuse.

### Producer and consumer paths already integrated

- Buffer writable descriptor paths reserve backing ownership before publishing GPU-dirty
  tracker state. Both whole-range and narrowed `ObtainWrittenBufferNow` paths are covered.
- `ObtainWrittenEpoch` memo hits also reserve ownership; the memoized fast path therefore
  does not bypass ownership updates.
- Image storage bindings, color targets, depth targets, and explicit GPU-written hooks
  reserve ownership before committing GPU-write state. Color-target claims use exact
  scissor byte ranges.
- CPU read/write faults consult the shared owner registry before the legacy VA-local
  fallback. CPU writes propagate CPU-dirty state to known aliases and invalidate
  overlapping image views by their Guest VAs.
- Publishing a buffer/image owner to Guest backing invalidates other known buffer and
  image representations so their next GPU use refreshes from the common backing bytes.
- Image-to-buffer materialization transfers exact backing ownership after the GPU copy;
  partial source claims are split so untouched image-owned bytes remain owned by the image.
- Image-to-image `TakeOverOwnedBytes` copies transfer the represented backing intervals
  between image SlotVector generations. The transfer is limited to the exact Guest-VA
  overlap ranges represented by the source ownership model.
- `FillBuffer`, `TryWriteDataGpu`, and `CopyBuffer` route through `ObtainBuffer`
  and its backing-claim hook. Their producer-level scheduler tests remain outstanding.

### BDA and store-log work already integrated

- BDA writes have a batch reservation/settle path: candidates are resolved/reserved before
  dispatch, aliases are protected, the written-page bitmap determines exact post-dispatch
  producer claims, and untouched reservations are cancelled.
- Ambiguous candidates represented by multiple live cache buffers are prepared using
  saved alias snapshots and common backing bytes. At settle, ownership is assigned to the
  actual written Guest-VA producer rather than guessed during preparation.
- Cancellation of untouched overlapping candidates reapplies protection to activated
  alias slices, preserving protection for bytes that were actually written.
- BDA mapping snapshots are revalidated before alias protection and activation. Stale
  backing translations and failed reservations reject producer writes rather than
  publishing ownership against an obsolete mapping.
- The BDA store-log path checks the shared registry as well as VA-local dirty/publication
  state. Stable previous owners are published before a logged write is applied; aliases
  are invalidated/marked CPU-modified afterward.
- The store-log path is fail-closed for unresolved owners, mapping transactions, pending
  publications, and GPU-dirty aliases. Refused records with a fully captured backing identity
  and complete alias set are now retained in an ordered retry FIFO; records without that
  identity still fail-stop. Retry ordering and race coverage remain validation blockers.
- `KYTY_BACKING_COHERENCE` is a startup-only diagnostic rollback switch. It cannot be
  changed while claims are live; disabling it restores VA-local tracking, not correct
  cross-alias coherence.

### Mapping, fault-path, and lookup fixes already integrated

- Guest backing aliases are queried by backing intervals, clipped to exact overlap and
  translated back to each Guest VA. The query handles source holes and split mappings.
- `GuestBackingAlias(vaddr, size)` exposes the process-lifetime backing view for a
  single mapped interval. Its pointer remains tied to the original physical backing bytes
  after the Guest VA is unmapped or remapped; a deferred BDA store can therefore retain a
  stable destination instead of resolving its old VA again. `TestGuestBackingAliasQuery`
  now checks that replacing a Guest VA with a different physical page does not redirect
  an already captured backing pointer. This protects destination identity, not ordering:
  the queue must still drain before mapping admission is released and before Guest accesses.
- `ApplyBdaStoreLog` now preflights every logged dword run before applying any record. If any
  run is refused because ownership or mapping state cannot be made coherent, the whole dispatch
  batch is left unapplied and the existing settle path fail-stops. This avoids publishing an
  accepted subset while another subset is already known to be unsafe. It is not a retry queue,
  and failures during the subsequent backing read/write phase are not made transactional.
- A logged store whose backing read or write fails during publication now also fail-stops. Such a
  record represents an executed shader store, not a disposable cache miss; continuing would
  silently lose it. The ordered retry queue and transactional publication are still outstanding.
- Mapping writers publish odd/even transaction generations around OS view changes,
  including nested remaps and rollback. Alias readers validate the generation before,
  during, and after the snapshot and fail fast rather than treating contention as no aliases.
- The backing alias lookup uses a lazy generation-tagged backing-offset-sorted vector,
  a non-aliased mapping fast path, and concurrent readers of the immutable cached index.
  Source intervals are partitioned at all overlapping alias boundaries. If the derived
  index mutex is contended, the GPU path scans the already shared-locked mapping table
  rather than blocking or treating contention as an empty alias set.
- Ownership interval queries, conflict discovery, partial publication, and splitting use
  ordered/overlap-limited lookups. The remaining linear work is on registry mutation and
  owner-wide transitions, not the optimized read-side probes.
- Mapping transactions invalidate clean-read verdict generations around odd/even
  publication boundaries, preventing pre-remap clean verdicts from surviving a mapping
  change.
- Alias-index rebuild and query locks on the GPU fault path use try-lock behavior; the
  fault path returns Busy instead of blocking behind a mapping-index writer.
- Retryable backing-resolution contention is distinguished from stable missing ownership.
  Guest-thread faults can leave the synchronous GPU callback before retrying; a clean page
  with no registry owner skips the extra command-lane handoff.
- GPU-thread unresolved backing faults fail closed rather than breaking into an unsafe
  fallback. The general deferred-instruction replay/retry case is still open and is
  tracked below.
- Mapping completion queues a coalesced asynchronous GPU-thread alias-watcher refresh.
  It refreshes tracked buffers and actively tracked images, rechecks the mapping generation,
  and requeues if another mapping transaction overlaps the scan.
- The latest mapping-admission fix gates command-stream submissions and drains admitted
  GPU work before `MapBacking`/`UnmapBacking` take address-space locks or publish an odd
  mapping generation. The guard spans commit/rollback and remapped-view resynchronization.
- `MappingGuard` now drains the pending BDA FIFO synchronously on the GPU lane after
  `WaitForIdle()` and before the map transaction starts; CP-initiated mappings drain directly
  on the GPU lane. A failed drain aborts the mapping rather than allowing a remap to overtake
  an unapplied store.

### Validation status

The source audit confirms these implementations exist, but does not establish that they
compile or behave correctly under load. Existing focused tests cover ownership transitions,
large-owner handoff, large disjoint interval lookup/handoff, and alias-query mapping changes.
Producer-level scheduler tests, broader model-based lifecycle tests, a deterministic
mapping-admission race test, supported-Windows build/CTest, and end-to-end emulator
validation remain separate acceptance requirements.

## Alias-watcher refresh retry hardening

- Buffer and image alias-watcher refresh now report whether their mapping snapshot was
  complete. A zero generation from `QueryGuestBackingAliases` means the non-blocking
  try-lock query did not obtain a stable snapshot; it is no longer silently treated as
  a successful refresh.
- The GPU-thread refresh command requeues itself when either cache reports an incomplete
  snapshot, or when the mapping generation changes during refresh. Existing watcher sets
  are retained on contention, so a failed attempt does not first remove the previous
  protection and then publish an incomplete replacement.
- A nonzero generation with an empty alias result is still accepted as a completed snapshot
  (for example, an image/buffer whose guest range is currently unmapped). This distinction
  avoids retrying forever for a stable empty result.
- This is deliberately a non-blocking retry protocol: the mapping writer never waits for the
  GPU lane, and the GPU lane never blocks on the mapping-table locks. Under sustained lock
  contention the refresh command can be requeued repeatedly; a future optimization could
  add bounded backoff or a dedicated generation-driven wakeup. That is not required for
  correctness once the conflicting lock holder makes progress.
- Validation still required: Windows U59 build/CTest and a deterministic test that holds the
  mapping/index lock while the refresh command runs, then verifies that a later retry installs
  the new buffer and image alias watchers. The workflow that started for the
  preceding source head was cancelled by subsequent documentation commits before
  checkout/build, so this change is not yet build- or runtime-verified.

## Correctness blockers

### 1. GPU-thread page faults during mapping contention — IMPLEMENTED / VALIDATION OPEN

- GuestAddressSpace::MapBacking and UnmapBacking acquire GuestGpu::MappingGuard before
  taking the address-space m_mutex. The guard therefore precedes both the outer address-space
  lock and the inner GuestBackingStore transaction mutex / odd generation publication.
- The guard serializes graphics, compute, flip-preparation, and Done admission through a
  recursive admission mutex. It then drains already-admitted GPU work with WaitForIdle().
  The gate remains held until the mapping transaction has committed and released its guard,
  so no new command-stream work can fault against a half-mutated mapping.
- Lock order is mapping-admission -> submission -> queue. The mapping guard is acquired
  before GuestAddressSpace::m_mutex, then before GuestBackingStore::m_transaction_mutex and
  any backing-map writer lock. It does not take m_submission_mutex itself; GPU submission
  entry points take admission first.
- SendCommand, SendCommandSync, and TrySendCommand intentionally remain outside submission
  admission. They are service work needed to complete readbacks/maintenance while the mapping
  thread drains. WaitForIdle includes pending service commands in its drain.
- A mapping initiated on the GPU thread skips WaitForIdle because it is already executing
  serially on that lane; waiting for itself would deadlock. It still holds admission against
  concurrent CPU-side submissions.
- Nested/rollback MapFixed transactions execute under the outer MapBacking/UnmapBacking guard.
  The outer operation retains admission through rollback, remapped-view resynchronization, and
  final generation publication.
- Historical review finding: QueryAliases previously used blocking backing-index locks on
  the GPU fault path. Those locks now use try-locks and return Busy on contention.
- This replaces the unsafe protocol where a writer could publish an odd generation and then
  wait for the GPU command lane. The lane is now drained before the odd generation is published
  and remains closed to new submissions until commit.
- Validation still required: build on the supported Windows toolchain; run CTest including
  virtual-memory allocation tests; add/run a deterministic admission-vs-map race test proving
  (a) pre-admitted work completes before the generation turns odd, (b) concurrent submissions
  cannot enter until the generation is even, (c) service commands can complete, and (d) nested
  rollback does not deadlock. An end-to-end emulator rerun must confirm the original
  owner-resolve-busy crash is gone. Implemented, not yet runtime-validated.

### 2. BDA writes through multiple aliases in one dispatch — IMPLEMENTED / VALIDATION OPEN

- The BDA page table no longer gives every cached Guest VA an independent GPU destination
  when the views overlap the same fully mapped, page-aligned backing bytes. During alias
  refresh, each backing page is assigned a canonical registered buffer page; every alias
  page-table entry points at that same Vulkan device address plus the page-relative offset.
  Thus stores and atomics through different Guest VAs in one dispatch operate on the same
  GPU bytes, with the GPU's normal execution order.
- The shader write bitmap records the original Guest VA. Before ownership settlement,
  SettleBdaWrites translates those written pages through the same alias-to-canonical map.
  The canonical producer claim is activated for the actual written backing pages, while
  the saved alias snapshot keeps every corresponding VA view protected. Untouched candidate
  slices are cancelled and unprotected without clearing protection for written aliases.
- The batch preflight remains deliberately fail-closed if distinct producers still claim
  overlapping canonical backing bytes after translation. That is a genuine ownership
  ambiguity, not a way to resolve write order; the page bitmap cannot reconstruct ordering
  between independent GPU destinations. Partial backing pages, unstable mapping snapshots,
  and aliases that cannot be represented by the page table also remain unsupported.
- The GPU integration test `CheckBdaWritesSettle` now maps one direct-memory allocation at
  two Guest VAs, registers cache buffers for both views, and performs a store plus atomic
  through the first view followed by another atomic through the alias in the same dispatch.
  It checks the ordered final value and alias-wide GPU protection. This test is compiled by
  the supported Windows workflow but requires the Vulkan runtime test environment to execute.
- Remaining acceptance: execute the integration test on a supported Vulkan device; add
  coverage for same-alias and cross-alias writes across multiple pages, partial-page rejection,
  overlapping candidates, map/unmap and buffer retirement; verify final backing bytes and
  owner metadata agree. Keep the pre-dispatch guard for cases that cannot be proven to share
  the canonical GPU destination.

### 3. BDA store-log writes overlapping aliases — OPEN / BLOCKING

- Stable central owners overlapping a store-log dword are now published through the
  shared resolver before the logged write is applied; all mapped VA views are invalidated
  and marked CPU-modified so subsequent GPU use uploads the common backing value.
- Mapping transactions, unresolved GPU-dirty ranges, and pending publications can still
  refuse a dword. The settle path now fail-stops on any refused store-log record instead of
  continuing with stale backing bytes. Store-log overflow also fail-stops: the shader has already
  executed stores that did not fit in the log.
- The current implementation is still correctness-first and fail-closed: a batch is
  preflighted in full, and a refused dword or a backing read/write failure stops the dispatch
  rather than applying a partial batch or silently dropping a shader store. Store-log overflow
  also fail-stops because the shader has already executed stores whose records were not retained.
- The prerequisite for stable retry destinations is implemented: GuestBackingAlias exposes a
  process-lifetime backing pointer for one fully mapped interval, and its regression fixture
  verifies that the pointer continues to identify the original physical bytes after the Guest VA
  is unmapped/remapped. This pointer is a destination identity only; it is not an access barrier.
- Mapping admission is implemented: mapping writers close submission admission and drain admitted
  GPU work before taking the address-space mapping lock or publishing an odd mapping generation.
  This can become the mapping-side queue drain point, but the queue drain hook is not installed yet.
- Queue implementation has started in BufferCache. Refused preflight batches capture their
  complete original sequence; a runtime backing read/write failure captures only the unapplied
  suffix, because earlier records already form a committed prefix. Each record retains the dword
  address, value, byte mask, and—only when a stable mapping snapshot proves the complete dword
  is one direct-memory interval—the process-lifetime GuestBackingAlias pointer plus its original
  backing offset. Holes, non-direct mappings, split intervals, or a changing map generation are
  marked as lacking a captured backing identity and must be resolved again by a future drain.
- The host virtual-memory fixture now checks the exact one-dword backing translation used
  to qualify that identity: source VA, backing offset, byte size, and an unchanged even
  mapping generation. This validates the metadata prerequisite, not queue draining or retry.
- Pending BDA records retain the exact, deduplicated alias-view ranges observed for their
  source dword, the stable backing pointer/offset, and the admission map generation. Admission
  accepts that identity only when the dword is one fully backed interval, every alias reports
  the same source/offset/size, and the generation remains stable. The virtual-memory regression
  fixture checks both Guest views and their exact offsets.
- `DrainPendingBdaStores` is GPU-thread-only. It revalidates the current backing pointer,
  backing offset, complete alias set, and stable map generation before each record; it applies
  records one at a time through the existing owner/publication preflight and removes only the
  successfully applied FIFO prefix. A refused front record and its suffix remain queued.
  Re-entry into queue admission is suppressed while the drain calls the shared apply path.
- Each stable queue record acquires an all-access watcher on every deduplicated alias before
  publishing the pending flag. This forces both Guest reads and writes to fault. The watcher
  references are released only after that record is applied; overlapping records therefore
  retain independent reference counts. Destruction with unapplied records is fail-stop.
- Guest fault handling checks the atomic pending flag and synchronously drains on the GPU lane
  before owner resolution or the VA-local fallback, including for aliases not GPU-mapped.
  `MappingGuard` drains after `WaitForIdle()` and before a map/unmap transaction; CP-initiated
  mapping drains directly. `PrepareBdaWrites` drains before a newer BDA dispatch;
  `BufferCache::ObtainBuffer`, the public `TextureCache` lookup/binding/refresh/clear entry
  points, and `SynchronizeGpuBackingForRead` drain before GPU-side buffer/image backing reads.
  CP-side clean-backing reads explicitly drain before their fast path, which otherwise would not
  fault. Buffer producer-claim admission drains before a newer GPU writer can reserve overlapping
  backing bytes; image producer entry points drain before taking the texture-cache lock. Shutdown
  drains before stopping the GPU lane.
- Settle may defer only when every queued record has a stable backing identity and a nonempty
  complete alias set protected by all-access watchers. Unbacked, split, ambiguous, or unstable
  records still fail-stop. Store-log overflow remains fatal because the shader has already
  executed stores that were never retained.
- Still blocking: validate that every GPU producer/consumer path that can touch the same backing
  bytes observes the queue barrier, and prove ordering against overlapping BDA producer claims
  and pending publications. Add deterministic tests for successful-prefix retry, refusal at the
  front, masked byte/short stores and neighbouring bytes, overlapping records, alias Guest
  reads/writes, mapping transactions, concurrent faults, and producer overlap.
- Store-log overflow remains a separate unrecoverable condition until the shader log has a
  lossless spill/capacity protocol; a retry queue cannot reconstruct records the shader never
  retained.
- Required tests: ordered partial-prefix retry, masked byte/short stores and neighbouring bytes,
  overlapping records, aliases, pending claims/publications, map/unmap/remap ordering, Guest
  read/write barriers, and overflow fail-stop. Acceptance requires exact final backing bytes and
  no dropped guest writes.

### 4. Mapping-snapshot contention in BDA preparation — PARTIALLY FIXED / VALIDATION OPEN

- The BDA path runs on the GPU command lane before dispatch. Mapping writers acquire the
  mapping-admission guard and drain that lane before publishing an odd mapping generation;
  the GPU lane must therefore never wait for the mapping writer's map lock.
- A separate, real contention case existed in the lazily rebuilt backing-alias interval index:
  another reader could hold its index mutex while the GPU lane queried aliases. Returning
  Busy here caused BDA preparation to hit a fatal path even though the mapping snapshot itself
  was stable.
- QueryAliases now falls back to an exhaustive scan of the already shared-locked mapping
  table when the derived index mutex is busy. It does not block, does not publish a partial
  snapshot, and validates the same mapping generation before returning. The fallback is
  intentionally O(number of mappings squared) and should be rare; a generation-driven index
  rebuild/wakeup can replace it later if profiling justifies the complexity.
- A zero/odd mapping generation or failure to acquire the actual map snapshot remains
  fail-closed: proceeding without alias ownership would be unsafe. The admission protocol is
  intended to make that state unreachable during dispatch preparation, but it still needs a
  deterministic race test.
- Acceptance: deterministic mapping-change and concurrent-index-reader tests; no deadlock,
  stale snapshot, orphaned reservation, or dispatch recorded without a valid ownership plan.

### 5. Alias-query correctness and lifecycle — IMPLEMENTED / VALIDATION OPEN

- The old augmented interval tree and per-mapping alias flags have been removed.
  `QueryAliases` uses a generation-tagged sorted vector of mapping entries and clips
  each source interval against every overlapping backing mapping. It partitions the
  source view itself at alias boundaries, preserving exact source/alias VA
  correspondence across partial overlaps.
- If the derived-index mutex is busy, the query uses an exhaustive scan of the
  stable shared-locked mapping table. It never waits for the index mutex on the GPU
  path. A mapping-table lock conflict or odd/changed mapping generation still fails
  closed and requires retry; it is not interpreted as an empty alias set.
- The `TestGuestBackingAliasQuery` fixture covers whole-range and partial translation,
  overlap partitioning, source holes, split mappings, unmap/remap, mapping-generation changes,
  and the lifetime of a captured backing pointer across replacement of its Guest VA. Its
  expected offsets were corrected to match the
  fixture's actual mapping arguments (`physical` for the first source byte and
  `physical + page` for the second page).
- Remaining acceptance: run the fixture in the supported Windows CTest matrix and
  add randomized/model-based mapping sequences for long/nested/adjacent ranges,
  failed-unmap rollback, and concurrent readers during generation changes.

### 6. Ownership-registry invariants and lifecycle — OPEN / VALIDATION

- Keep tests for disjoint fragments, exact partial publication, cancellation,
  transfer, resource retirement, slot-generation reuse, and stale completion.
- A fixed-seed fragment-transition model now interleaves partial activation and
  cancellation across 64 disjoint slices. After every operation it checks global
  ordering/disjointness, exact Guest-VA correspondence, live state/claim identity,
  cancellation removal, and that rejected duplicate transitions do not advance
  the registry generation. Broader randomized sequences that include publication,
  transfer, retirement, and stale completion remain open.
- The vector-backed write path remains linear (rebuild/sort and owner-wide scans).
  This is a performance limitation, not a reason to weaken the correctness gate.

## Validation gate

- [ ] The U59 workflow completes successfully on `research/memory-residency`.
- [ ] The emulator and `backing_ownership_tests` compile on the supported Windows toolchain.
- [ ] All non-GPU CTest targets in the workflow pass.
- [ ] Alias-index model tests pass.
- [ ] BDA producer/store-log tests pass.
- [ ] GPU-thread/mapping-contention race is either proven unreachable with a test or
      handled by an explicit safe protocol.
- [ ] End-to-end emulator run exercises CPU alias read/write, buffer/image GPU writes,
      BDA writes, map/unmap/remap, and resource destruction/reuse.
- [ ] A/B rollback run with `KYTY_BACKING_COHERENCE=0` confirms the diagnostic fallback
      remains usable; it is not considered a correctness fallback for aliasing workloads.

## Optimization gate

Do not replace the registry vector, add lock-free mutation, or tune fault-path costs
until all correctness blockers above are closed and the validation gate is green.
After that, measure scaling and frame-level impact with reproducible workloads; do not
treat synthetic microbenchmark timings as emulator performance claims.


## Documentation and implementation consistency (2027-01-01)

The alias-query implementation and its regression fixture have now been audited
against the current source. The earlier tree-based description is obsolete: the
runtime uses a sorted mapping vector plus exact overlap partitioning and a
non-blocking linear fallback for derived-index contention. The test's backing
offset expectations are based on the actual `KernelMapNamedDirectMemory` offsets,
not on a presumed page shift.

The BDA multi-alias dispatch path is source-integrated and has a focused GPU
integration test, but its Vulkan execution remains open. The BDA store-log retry
queue is still a correctness blocker. Mapping-admission and alias-watcher retry
hardening are implemented but still need deterministic concurrency tests.

The most recent source-bearing Windows workflow was cancelled by the subsequent
documentation-only pushes before checkout/build. There is no completed Windows
build/CTest result for the current branch head. This documentation does not claim
that build, CTest, or GPU runtime validation has passed. Keep the validation gate
open until a workflow completes and the Vulkan-only tests are run on a supported
device.
