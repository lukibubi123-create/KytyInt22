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

### 1. GPU-thread page faults during mapping contention — OPEN / BLOCKING

- `HandleFault` does not wait on an odd mapping generation when running on the GPU
  thread, because a mapping writer may be waiting for that same command lane.
- GPU-thread faults now fail closed when the mapping generation is unstable or central
  ownership resolution reports Busy; they no longer continue through VA-local readback
  and report success with potentially stale bytes.
- This is a containment fix, not deferred instruction replay: the host fault may still
  become a fatal guest-process fault under this interleaving.
- Required work: add a real deferral/replay protocol or redesign transaction admission
  so a mapping writer cannot expose this state to a faulting GPU command. Do not add a
  GPU-thread spin, yield loop, or blocking wait.
- Code-review finding (2026-12-30): `MappingTransaction` publishes an odd
  `s_backing_map_generation` for the complete OS-view + map-table mutation. Its own
  comment explicitly allows the writer to wait for the GPU command lane (notably during
  unmap). A GPU command that faults in that interval cannot wait for the writer, and
  `HandleFault` deliberately returns false for the unstable generation / Busy result.
  The observed `owner-resolve-busy` followed by the AV is therefore the expected
  consequence of this admission protocol, not evidence of an invalid guest VA or a
  missing backing owner. The current log does not distinguish whether the generation
  was already odd at entry or changed during owner publication, but both lead to the
  same unsafe admission window.
- Additional lock bug fixed: `QueryAliases` previously used blocking shared/exclusive
  locks for the lazily rebuilt backing index even though it runs on the GPU fault path.
  It now uses try-locks for the initial reader, rebuild, and post-rebuild reader locks;
  contention returns immediately instead of potentially deadlocking the GPU lane.
  This removes a hidden blocking edge, but it does not by itself make a Busy fault
  recoverable.
- Remaining root fix: serialize mapping-writer admission against GPU command execution
  *before* publishing the odd generation, with a gate that prevents new GPU commands
  from entering until the map transaction commits. A one-shot GPU drain is insufficient:
  the command lane can resume and fault after the drain but before/during the mapping
  transaction. The gate must cover that gap and must not be acquired while holding a
  lock needed by GPU completion. Alternatively implement deferred fault replay. Until
  that protocol and a deterministic race test exist, this blocker remains OPEN.
- Acceptance: deterministic race test covering map/unmap writer admission, GPU fault,
  command-lane progress, and correct bytes; no deadlock and no stale VA-local fallback.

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
