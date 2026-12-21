# Draw/Commit CPU review

Branch: `ci/linux-release/u59-windows-20261118-int22`

Scope: static review of the normal draw-preparation, certificate-validation, command-processor commit, and submission paths. No performance claim is considered proven without an uninstrumented runtime comparison.

## Checklist

- [x] Identify the per-draw statistics-summary call path in `Engine::Commit`; it was disabled in commit `6370ee3`, with no runtime improvement reported.
- [x] Trace the default draw-prep certificate mode and its coherence-log validation path.
- [x] Verify the correctness invariants of `Coherence::Summary` against `Coherence::Log::Check`, including wraparound, wide ranges, universe entries, and concurrent publication.
- [x] Trace read-set construction, sorting/coalescing, and certificate-range generation costs.
- [x] Trace successful prepared-draw validation through binding-plan application and the ordinary draw/dispatch path.
- [x] Inspect command-processor sequencing, window draining, and submission batching for per-draw synchronization or redundant work.
- [x] Review memory/coherence bookkeeping costs on the producer side that scale with draw count.
- [x] Record findings with file/function references and classify confidence (confirmed / plausible / needs runtime proof).
- [x] Make only narrowly justified changes; preserve a clean revert path.
- [ ] Build status: pending local Windows build and in-game comparison; GitHub unit-test build/run intentionally skipped to keep the release build focused.

## Findings so far

### F-01 — Repeated coherence-log scans are a small, measurable CPU cost (not the primary suspect)

In `drawPrep.cpp`, `CertificateHolds()` defaults to log certificates. Unless `KYTY_CERT_LOG_SUMMARY` is enabled, every prepared draw calls `Coherence::g_log.Check(prepared.coherence_generation, Coherence::Generation(), cert_ranges, ...)`. The log check iterates generations in the preparation-to-commit interval and tests each transition against the certificate ranges. With a deep preparation window, the same log entries can be revisited by multiple commits.

The source itself documents the repeated-walk cost and an existing summary optimization. `Coherence::Summary` ingests each log entry once into a sparse 64-KiB-block table; a clean summary result avoids the exact log walk, while uncertain intervals fall back to the exact check. The optimization is currently opt-in (default off).

Status: static invariant review covered initial baseline, monotonically ingested generations, wide/universe entries, sparse 64-KiB blocks, concurrent slot publication, and conservative fallback when an entry is unreadable or recycled. Existing `TestLogSummaryMatchesCheck()` compares every summary-clean verdict with the exact log walk, including universe entries and empty intervals. No false-clean path was found. Ring-wrap/high-address coverage is limited, so the summary remains opt-in. The code's prior measurement attributes about 1.6% of CP time in one scene to these repeated walks; not the primary suspect.

### F-02 — Read-set construction sorted every draw even when reads arrive in address order (confirmed code path; optimization enabled)

`ReadSet::Finish()` builds an index array, checks whether reads are already sorted, and otherwise sorts and merges them. The existing `KYTY_DRAW_PREP_LEAN=r` implementation performs the same merge online as reads arrive in address order; when the order breaks it switches back to the ordinary path. It preserves the same limits, coalescing rules, overlap-byte consistency checks, and final certificate ranges. `TestReadSetLeanMatchesPlain()` compares the online and ordinary paths across randomized inputs, including the fallback to the ordinary path.

Change: unset `KYTY_DRAW_PREP_LEAN` now enables `r|c` by default. `r` removes the per-draw sort when reads arrive in address order; it falls back to the ordinary path when they do not. `c` reserves two worker slots per claim-counter update when at least four are unclaimed, reducing contention without changing retirement order. Explicit `KYTY_DRAW_PREP_LEAN=0` still disables both; `d` (shader digest cache) remains opt-in.

Coverage: `TestReadSetLeanMatchesPlain()` checks equivalence of the read-set path; `TestWindowConcurrent(..., batch=2/4)` checks exactly-once preparation and in-order retirement under batched claims.

Commits: `8405b83` (read-set default), `3f0daf6` (batched claims default), `a0e8f56` (header documentation).

Status: static review only; not yet compiled or runtime-compared on the Windows game build.

### F-03 — Sequentially consistent handoff on every draw drained the store buffer (high-confidence hot-path cost; Windows optimization enabled)

With `KYTY_CP_SEQ=1`, the resolver calls `Sequencer::NoteExecuted()` for each completed op, including each draw. With `KYTY_HANDOFF_LEAN` unset, this uses sequentially consistent publication and parked-state checks. The same GPU thread also retires each DrawPrep window head with a sequentially consistent `m_head` store. On x86 these seq_cst handoffs can compile to locked operations and drain the store buffer on the draw path.

The existing Windows-only lean protocol replaces those per-draw handoffs with release/acquire operations and a compiler barrier. The parking side uses `FlushProcessWriteBuffers()` before its final predicate re-check; the code documents the asymmetric-fence argument that prevents lost wakes. This fence is paid only when a peer actually parks. The resolver-side publication path is the one covered; the command recorder ring uses its own protocol and is not changed here.

Change: unset `KYTY_HANDOFF_LEAN` now enables the existing protocol on Windows; explicit `KYTY_HANDOFF_LEAN=0` retains the seq_cst path. Non-Windows remains off. No synchronization algorithm was rewritten.

Confidence: the per-draw seq_cst handoff cost is directly visible in the code and comments; actual frame-time benefit and Windows wake behavior still require build/runtime validation. This is a more relevant candidate than the certificate summary's documented ~1.6% CP cost, but must be tested carefully because it changes a concurrency protocol.

Commit: `e087f2f` (implementation), `71e9293` (registration comment).

### F-04 — Locked atomic increments in statistics counters on every draw (directly documented cost; single-writer path enabled)

`OwnedCounters::Add()` was doing a relaxed atomic `fetch_add` for every draw-path statistic when its switch was unset. The header documents that these counters are GPU-thread-owned, that a continuation draw takes about 17 increments, and that each locked add costs roughly 20–25 cycles. The counters feed only periodic diagnostic summaries and do not affect emulation. The call sites in `renderDraw.cpp`, `drawPrep.cpp`, `drawRun.cpp`, and `bindingPlan.cpp` are on the GPU-thread commit path.

Change: unset `KYTY_CP_OWNED_COUNTERS` now selects the existing single-writer relaxed load/store path. Explicit `=0` keeps atomic increments; `=verify` detects foreign-thread writes and falls back to atomic increments for them. This removes avoidable locked RMWs from the draw hot path without changing counter values or rendering decisions.

Commit: `f405a4f`.

Status: static call-site audit; build/runtime validation pending.

### F-05 — Recomputed per-stage run eligibility on every continuation (documented invariant; fast path enabled)

In `RenderExecutor::ExecutePreparedDraw()`, after a draw has already matched and continued the previous run, the default path still walks every stage and its image bindings to re-check program eligibility (GDS, shader writes, fault-buffer binding) and attachment/storage-image exclusions. It also recomputes whether the program writes buffers. The existing `KYTY_DRAW_RUN_CONT_ELIGIBLE=1` path uses the record's eligibility instead.

The code's invariant is explicit: a continuation has the same programs, texture bindings and attachments as its record; the other mutable conditions (engine commit, validation, key, mesh/indirect, stage count, shader writes, feedback, rendering instance and clears) remain checked on every draw. The fast path is gated to an active run with no pipeline-swap or texture-delta mode and an unchanged writes policy.

Change: unset `KYTY_DRAW_RUN_CONT_ELIGIBLE` now enables that existing fast path. Explicit `=0` retains the full per-stage re-check; `verify` and `exit` still run the full check and compare it with the record. The audit also found that changing the live `KYTY_DRAW_RUN_FAULT_BUFFER` switch did not invalidate an active run; added `NoteForeignActivity()` on that switch so the record cannot cross an eligibility-policy change.

Commits: `66081c4` (fast path default), `2fed6af` (header documentation), `73e19de` (fault-buffer switch invalidation).

Status: static invariant review; the dedicated runtime verify path and an in-game comparison are still required.

### F-06 — Unused certificate-size statistics walked every read range (measured ~0.8% CP; lazy skip enabled)

After a successful certificate validation, `CountCertificate()` iterated every read range and digest range to sum byte counts for profiler frame events. With frame events disabled those sums were discarded. The source documents that, in one Sky Garden measurement with untouched certificates, this extra walk cost about 0.8% of CP time.

Change: `KYTY_CERT_COUNT_LAZY` now defaults on, so the walk is skipped when `Profiler::FrameEventsOn()` is false. When frame events are enabled, all counters are still collected. Explicit `KYTY_CERT_COUNT_LAZY=0` preserves the old always-count behavior.

Commit: `94ba7a0`.

Status: exact diagnostic-only work removed from the default non-profiler path; build pending.

### F-07 — Rechecking every read range for GPU-clean state when no transition ever touched it (documented ~4.7% CP; shortcut enabled)

After the coherence-log check reports no conflicting transition, `AllCleanAfterLog()` normally calls the exact GPU-clean predicate over every read range. The existing `KYTY_CLEAN_UNTOUCHED` shortcut records on the preparing worker whether any page in the read/digest certificate has ever been touched by a GPU-side transition. Those marks are sticky and are written inside `Coherence::Log::Append` before the transition becomes observable. If the log interval is clean and the certificate was untouched, the exact clean pass is unnecessary: an unclean state would require a transition either before the worker's page check (which the sticky mark sees) or after the preparation generation (which the log check sees).

The source documents the complete set of marking sources and the ordering invariant. During review I found one missing case: `CleanVerdict::Invalidate()` logs `Source::Universe` with an all-address range, but the page tracker previously ignored `DiagSource::Count`. That would have made the untouched shortcut unsafe after an unknown-range invalidation. Fixed `GpuTouched::NoteTransition()` to set its universe flag whenever the range extends beyond the 48-bit guest address space, even when the source is otherwise untracked. The optimization requires `KYTY_CP_SEQ=1`, which is the runtime mode recorded in the user's previous run. Existing `verify` and `exit` modes retain the exact check and compare it with the shortcut.

Change: unset `KYTY_CLEAN_UNTOUCHED` now enables the shortcut by default; explicit `=0` keeps the exact per-range pass. If the sequencer is disabled, `ReadsUntouched()` declines to certify and the exact pass remains in place.

Commits: `5b48871` (shortcut default), `3e019e3` (universe invalidation marking), `8c9dd0b` (unit test for coarse and fine universe marks).

Status: static ordering review; no marking source omitted in the source's documented list. Runtime verification and build remain pending.

### F-08 — Per-draw command-processor diagnostics were compiled into the emulator by default (confirmed; default disabled)

KYTY_CP_DIAGNOSTICS gates CommitStats and buffer-lookup diagnostic hooks. Its header documents that even when runtime switches are unset, the compiled hooks accounted for roughly 2–3% of command-processor operations in a Sky Garden profile. The CMake option applied only to kyty_emulator, while test targets retain the diagnostic implementation.

Change: CMake now defaults KYTY_CP_DIAGNOSTICS to OFF. The emulator compiles those hooks out; setting -DKYTY_CP_DIAGNOSTICS=ON restores them for profiling. This does not disable normal renderer logging or the separate runtime diagnostic systems.

Commits: a5e25d4 (default off), 9234033 (header comment).

Status: source-level configuration change. The Windows workflow explicitly passes KYTY_CP_DIAGNOSTICS=OFF and skips unit-test build/run (BUILD_TESTING=OFF). Existing local CMake caches retain their old value, so reconfigure once with -DKYTY_CP_DIAGNOSTICS=OFF before rebuilding the emulator/DLL.

### F-09 — Pipeline changes explain many DrawRun starts, but not yet a demonstrated CPU bottleneck

The earlier CommitStats sample reported that 56% of DrawRun start reasons were pipeline changes. This is a reason distribution among starts, not 56% of CPU time. In the same measured section, 113 newly observed pipelines were all driver-cache hits and shader compilation was effectively absent. That rules against shader compilation as the dominant cost in that sample, but not against the CPU cost of pipeline lookup, render-state preparation, or pipeline binding.

RenderExecutor::ExecutePreparedDraw() first accepts a prepared pipeline from PlannedPipeline() when the binding plan is valid; otherwise it calls PipelineCache::TryGetGraphicsPipeline(). PlanBindings() can prefetch the binding pipeline on a worker. Next useful measurement is the uninstrumented frequency of planned-pipeline hits versus fallback lookups, plus the time in pipeline selection and the adjacent render-target acquisition phases. Do not broaden reuse across pipeline changes until compatibility and attachment side effects are proven.

Status: static trace only; no code change.

### F-10 — DrawRun structure hashing is a candidate only when DrawRun is enabled

DrawPrep::FillSlot() calls DrawRun::StructureKey() only while DrawRun::Enabled() is true. That function hashes the full HW::Context object, a normalized copy of HW::UserConfig, and the image/sampler descriptor words from the prepared stages. The hash is computed on the preparation thread, not in Engine::Commit().

This is a plausible per-draw cost in a run-enabled workload, but the context hash is a single contiguous XXH3 pass and the descriptor vectors are typically short. There is no safe incremental context-hash cache in the current API: register writes do not expose one shared mutation generation covering all bytes included in the key. Introducing a cached hash without such a generation could reuse a stale key and incorrectly continue a draw run.

Status: no change. Do not implement incremental hashing until a trustworthy context mutation epoch exists and an uninstrumented profile shows this work is material.

## Next review order

1. Rebuild with the new KYTY_CP_DIAGNOSTICS=OFF default and compare the same scene without diagnostic switches.
2. If CPU time is still high, instrument planned-pipeline hit rate and separate pipeline lookup from target acquisition. The old 56% reason count alone is insufficient to justify a pipeline reuse change.
3. Only investigate incremental StructureKey hashing if DrawRun is enabled in the actual launch configuration and its worker-side cost is measured.
4. Defer BufferCache range-signature changes: ObtainReadBindingMemo() is guarded by sync epoch, range signature, and buffer-structure epoch. Weakening any of those checks is a correctness change, not a cheap cache tweak.


### F-11 — The coherence-log certificate reread the same transition history for many commits

With the default log certificate, every prepared draw checks the coherence log from its preparation generation to the current generation. The exact walk is correct, but its cost grows with the number of transitions in that interval; with a deep preparation window, many commits reread overlapping history. The source documents this at about 1.6% of command-processor time in the original Pirate Island profile.

The existing `Coherence::Summary` ingests each transition once into a conservative newest-generation-per-64-KiB-block table. A summary-clean answer is sufficient; every uncertain or dirty answer still falls back to the exact `Coherence::Log::Check`. Thus this does not weaken the certificate or change which draws are accepted.

Change: `KYTY_CERT_LOG_SUMMARY` now defaults to on. Explicit `=0` restores the old exact-walk-only path; `=verify` / `=2` still runs both and lets the exact walk decide.

Commit: `9a130db`.

Status: static review of the conservative fallback path; Windows build and same-scene frametime comparison pending.
