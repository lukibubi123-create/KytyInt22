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

### 2. BDA writes through multiple aliases in one dispatch — OPEN / BLOCKING

- Ambiguous candidates are prepared and protected before dispatch; the written-page
  bitmap selects the actual Guest-VA producer at settle.
- If one dispatch writes the same backing bytes through two different cached VA
  representations, the second overlapping producer claim is rejected. The bitmap does
  not provide store ordering, so choosing a winner would be unsafe.
- Required work: either prove/encode a single-producer invariant for a dispatch, or
  introduce a batch-wide producer/ordering model. Until then, the path must fail closed
  before any ambiguous result can be silently accepted.
- Acceptance: producer-level test for same-alias and cross-alias writes, partial pages,
  and overlapping candidates; final backing bytes and owner metadata must agree.

### 3. BDA store-log writes overlapping aliases — OPEN / BLOCKING

- Stable central owners overlapping a store-log dword are now published through the
  shared resolver before the logged write is applied; all mapped VA views are invalidated
  and marked CPU-modified so subsequent GPU use uploads the common backing value.
- Mapping transactions, unresolved GPU-dirty ranges, and pending publications can still
  refuse a dword; the current store-log API counts those records as dropped rather than
  retaining them for a later retry. Pending BDA producers are not yet merged with the log.
- Required work: retain and retry refused records after mapping/publication progress, and
  preserve dword masks and ordering when a store overlaps a pending BDA producer.
- Acceptance: tests for disjoint stores, partial dword masks, aliases, pending claims,
  mapping contention, and exact byte results; no dropped guest writes.

### 4. Mapping-snapshot contention in BDA preparation — OPEN / BLOCKING

- BDA preparation currently treats an unavailable/unstable mapping snapshot as a
  fail-closed fatal condition; it is not a resumable producer queue.
- Required work: prove the GPU-thread call ordering makes this impossible, or add a
  safe retry/abort contract that does not wait on the GPU thread for a mapping writer
  that is waiting on the GPU lane.
- Acceptance: deterministic mapping-change race test; no deadlock, stale snapshot,
  orphaned reservation, or dispatch recorded without a valid ownership plan.

### 5. Alias-index correctness and lifecycle — OPEN / VALIDATION

- The lazy backing-offset segment tree and per-mapping alias flags need executable
  tests for long intervals, nested/adjacent mappings, split/unmap/remap, failed unmap
  rollback, and concurrent readers during generation changes.
- Acceptance: compare indexed results against a simple exhaustive reference model
  over randomized mapping sets and operation sequences.

### 6. Ownership-registry invariants and lifecycle — OPEN / VALIDATION

- Keep tests for disjoint fragments, exact partial publication, cancellation,
  transfer, resource retirement, slot-generation reuse, and stale completion.
- Add randomized/model-based operation sequences that assert: live entries are
  globally disjoint, every fragment preserves its Guest-VA correspondence, and
  failed transitions do not mutate generation or state.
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
