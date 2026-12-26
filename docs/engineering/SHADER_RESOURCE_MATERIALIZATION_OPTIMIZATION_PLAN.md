# Shader resource materialization — optimization plan

**Working branch:** `diagnostic/materialization-phase-split`  
**Known-good baseline (do not modify):** `feature/dlss-async-compute-3070` @ `785e5f2abbe12f8ae02aa44f12bf3cf6e09df232`  
**Hardware used for the captured workload:** RTX 3070  
**Status:** P1–P4 are implemented; user-run builds showed no noticeable runtime improvement, so no gain is established. P7 is now the primary large optimization workstream: reduce the work performed by successful SRT trace replay, not merely increase its hit rate. The first source review has identified concrete interpreter costs, but no replacement design is selected until operation mix and per-path cost are measured. P5–P6 remain secondary investigation areas.

## Measurement baseline and interpretation

The captured heavy-scene logs show roughly 9,000–11,000 materialization calls per frame and about 32–40 ms/frame of *aggregate* materialization CPU time in the worst segment. This is accumulated CPU time across worker activity; it is not automatically equivalent to additional wall-clock frame latency.

The phase split identifies SRT refresh as the largest resource-materialization phase. In the later split, its two parts are of comparable size:

- active-source discovery (`srt_active`): approximately 1.6–2.0 µs/slot;
- flattened SRT refresh / reads (`srt_flat`): approximately 1.5–1.9 µs/slot.

Buffers, images, samplers and specialization are individually smaller in the same captures. Indirect-image materialization counters are zero for the captured workload, so that path is not a current priority. Trace replay serves most refreshes, but a trace hit still replays operations and copies results; the hit rate must not be interpreted as eliminated work.

## Prioritized optimization backlog

Priorities are hypotheses to investigate, not claims that each item is a proven bottleneck. The numbered order is the default implementation order, but dependencies can override it when a lower-numbered item requires groundwork. Record that dependency explicitly rather than silently reordering work.

### Priority order versus implementation dependencies

- P1, P2 and P3 all target the successful SRT trace path. They are small, separable changes and do not depend on one another for correctness; they are grouped first because the measured workload spends a large share of resource-materialization CPU in SRT.
- The concrete code changes for P1–P3 are implemented. Their profiling follow-ups are **not** prerequisites for considering the code changes implemented; they are investigation tasks for deciding whether further optimization is justified.
- The combined P1–P3 changes still need validation. The user explicitly requested continuing with P4 before that test because P1–P3 produced no apparent improvement; this is a deliberate priority override, not a hidden dependency.
- P4 now starts with a narrow normal-SRT flat-run optimization. Validate it together with P1–P3 where possible; if correctness or performance results require isolation, use individual commits/reverts rather than mixing further optimizations into the test.
- P5 (descriptors/specialization) and P6 (cross-cutting layout/allocation) remain later priorities.

### P1 — Remove avoidable per-slot scatter from SRT trace replay

**Implementation status:** <badge>Implemented</badge>  
**Validation status:** User tested the combined P1–P3 build; no noticeable improvement reported. Build runs; formal correctness/automated regression coverage remains open.

- [x] Verify and document the invariant that every unique `SrtRead` is appended with `flat_offset == srt_reads.size()` before insertion, while equivalent reads reuse an existing slot.
- [x] In `SrtTraceSession::FlatBuffer()`, replace `flat[ srt_reads[i].flat_offset ]` with sequential `flat[i]` stores; the invariant was verified as exhaustive.
- [x] Keep the result-reference resolution (trace result vs immediate) unchanged.
- [ ] Build and compare identical in-game captures; revert if the effect is within noise or correctness differs.

**Why first:** it is a narrow trace-hit-path change with a source-level invariant to verify, no change to guest reads or trace semantics, and a low-risk rollback. Expected gain is modest; measure rather than assume.

### P2 — Reduce SRT trace replay interpreter overhead

**Implementation status:** <badge>Implemented</badge>  
**Validation status:** Pending build, correctness and same-scene runtime comparison.  
**Implemented change:** Avoid unconditional walker lookup for trace operations that do not access a walker. `Pass`, `Extract`, `AddCarryExtract`, `Select` and `FlatMember` skip the `m_walkers[op.walker]` load; walker access is lazy for `Pure`, `UserData`, `ShaderBase`, `RawRead` and `FlatRun`. This is a narrow reduction in per-op work; benefit depends on the trace-op mix and is not yet measured.

- [x] Implement lazy walker lookup in `SrtTraceSession::RunOps()` (commit `ecfc431a63b71eae94b6bfd064877ec14c448e50`).
- [ ] Build and validate correctness; compare same-scene runtime captures.

**Follow-up investigation (separate from implementation/validation):**

- [ ] Measure `RunOps` time and operation counts by `SrtTraceOp::Kind`.
- [ ] Measure `Pure` frequency and the cost of the second `ValueOpcode` dispatch in `EvaluateInstWithOperands`.
- [ ] Measure operand-reference loads, immediate loads, walker indirection and `values`/`stash` traffic.
- [ ] Evaluate compact/specialized replay loops or fused common op sequences only after the distribution is known.
- [ ] Measure `RawRead`, `FlatRun` and `FlatMember` separately; preserve page-boundary, clean-backing and guest-memory semantics.

### P3 — Reduce active-source trace replay and fallback cost

**Implementation status:** <badge>Implemented</badge>  
**Validation status:** Pending build, correctness and same-scene runtime comparison.  
**Implemented change:** Remove the active-mask copy on successful trace replay. `SrtTraceSession::Active()` now returns a read-only span into the trace's `actives` storage. The trace is stable and read-only during serving, and the caller consumes a `span<const uint8_t>`. This removes `active.assign` and its byte copy on that path; runtime impact remains unmeasured.

- [x] Replace the successful trace replay active-mask copy with a read-only span (commit `0aa342da1e2bee9c17d22513b8e7419924ca312e`).
- [ ] Build and validate correctness; compare same-scene runtime captures.

**Follow-up investigation (separate from implementation/validation):**

- [ ] Measure active-mask byte count, density, and time spent in fallback initialization / `active.assign`.
- [ ] Measure trace condition-guard checks and distinguish trace-hit replay from graph-walk fallback.
- [ ] Measure `FindActiveSourcesImpl`: blocks visited, sources activated, pending-stack peak, condition evaluations and time.
- [ ] Inspect `flow_aliases`, epoch visit tags, unconditional successors and initial-mask setup for avoidable work.
- [ ] Consider compact active masks or avoiding copies only if downstream consumers can use the representation safely.

### P4 — Improve normal flattened-SRT evaluation

**Implementation status:** <badge>Implemented</badge>  
**Validation status:** User tested the P4 build; no noticeable improvement reported. Build runs; formal correctness/automated regression coverage remains open.  
**Implemented change:** In `SrtWalker::EvaluateFlatRun()`, retain each member's memo index when checking whether it can join a batched read, then reuse that index when publishing the returned word into the memo. Previously, every member's `FlatReadInstruction()` lookup was repeated after the memory read. The run shape, read order, memo-generation checks, page-boundary limits, clean-backing probe and scalar fallback are unchanged. This removes one repeated instruction/root-to-memo-index resolution per successfully batched member; the runtime benefit is not yet measured.

- [x] Cache each candidate member's memo index during run eligibility checks and reuse it during result publication (commit `f5991d78adfe5d675cec9f7e137b21fdd138cc1f`).
- [ ] Build and validate correctness; compare same-scene runtime captures.

**Follow-up investigation (separate from implementation/validation):**

- [ ] Measure `srt_reads` count and time by read shape.
- [ ] Measure `EvaluateFlatRun` run lengths, successful clean-backing batches, page splits and scalar fallbacks.
- [ ] Measure `RawRead` and `FlatRun` memory-read costs independently from address calculation.
- [ ] Measure clean vs ordinary evaluator work, clean-backing probes, GPU-fill slots and `EvaluateRoot` vs `Evaluate`.
- [ ] Inspect `srt_read_run_ends` construction and runtime grouping; avoid batching across different clean/ordinary contexts.
- [ ] Measure memo hit rate, generation handling, memo locality and nested `EvaluationContext` / tape storage.

### P7 — Reduce the actual cost of successful SRT trace replay (new primary workstream)

**Why this is now the top priority:** sampled runs already serve roughly 98–99% of refreshes. Raising hit rate is unlikely to matter much; the remaining cost is the replay itself. `SrtTraceSession::RunOps()` currently interprets every recorded operation on every hit. For each op it gathers up to five operands through ref/immediate indirection, dispatches a `switch` on `SrtTraceOp::Kind`, and `Pure` operations enter a second opcode-dispatch path through `EvaluateInstWithOperands()`. `NextCall()` also validates the request sequence and `RunOps()` advances through the op range for each coarse or scalar request.

**Source review findings (not yet a measured breakdown):**
- `RunOps()` is a generic per-operation interpreter; the 98–99% hit ratio does not bypass this loop.
- Operand resolution is performed before the switch for every op, even kinds whose operands may be simple or absent.
- `Pure` retains an `Inst*` and performs another instruction-opcode dispatch at replay time.
- `FlatRun` performs address/bounds checks, page splitting, clean-backing probes and possible scalar reads; it must remain a semantic boundary unless measurements justify a safe specialized path.
- `Select` and raw-read/flat-run guards are correctness-critical; a faster replay must preserve guard failure, variant retry and passthrough behavior exactly.

**Investigation and implementation sequence:**
- [x] Add opt-in per-kind counters for replayed ops, operand references/immediates, and aggregate time in `RunOps`; report only under `KYTY_SRT_TRACE_STATS`/verify (commit `b334eeacbd0efd67030daa5c9032d647c0c97271`).
- [ ] Break out `Pure`, `RawRead`, `FlatRun`, and simple-op costs; determine whether time is dominated by dispatch/operand resolution or guest-memory reads.
- [ ] Record representative trace lengths and op-kind distributions for the user's heavy scene; distinguish clean and ordinary walker operations.
- [ ] Prototype a compact replay representation that pre-resolves operand source descriptors (value index vs immediate) and avoids the per-op generic argument-gather loop where possible.
- [ ] Evaluate grouping/fusing common simple-op sequences and specializing common `Pure` opcodes; do this only after the histogram identifies dominant sequences.
- [ ] Preserve guard semantics, operation ordering, trace variant selection, guest reads, observers/read certificates, and fallback behavior.
- [ ] Compare same-scene before/after `RunOps` CPU time, total SRT time, MatStats, FPS and frame-time distribution; retain only a material repeatable gain.

**Current status:** source-level investigation completed its first pass and opt-in replay profiling is implemented. Awaiting a build and representative runtime log to identify the dominant operation classes. No replay optimization or performance gain is claimed.

### P5 — Reduce descriptor and specialization work

- [ ] Measure buffer, image, sampler and specialization loops by descriptor count and per-descriptor cost.
- [ ] Measure repeated source lookups / bounds checks and descriptor evaluations; skip only sources proven unused.
- [ ] Measure snapshot resize/clear/copy costs and vector capacity churn.
- [ ] Inspect image specialization (mip counts, null descriptors, aliases) and bindless sampler heap handling.
- [ ] Revisit per-call scans such as `masked_image` / `capture_reads` only if their measured cost is material.
- [ ] Buffer-refresh fusion has already been tested by the user without a meaningful difference; do not prioritize retesting it.
- [ ] Indirect-image lookup is not a current target while the measured workload continues to report zero indirect calls.

### P6 — Data layout, allocation and cross-cutting costs

- [ ] Count allocations/reallocations and capacity growth in hot refresh paths.
- [ ] Measure bytes copied in active masks, trace buffers, snapshots and scratch structures.
- [ ] Compare array-of-structures vs structure-of-arrays access for trace operations and resource plans.
- [ ] Check integer widths, alignment and cache locality where profiles identify a hot structure.
- [ ] Measure trace recording, failed recording, retry, backoff and abandon costs separately from successful replay.
- [ ] Correlate trace length, replay time, plan identity and guard outcomes.

## Explicitly deprioritized for this workload

- Indirect image descriptor optimization: observed `indirect_calls/frame=0`.
- Buffer refresh fusion: user-tested and showed no meaningful improvement.
- Increasing trace hit rate as an end in itself: current traces already serve roughly 98–99% in sampled intervals; replay work remains.
- Changes to the known-good baseline branch or unrelated DLSS/VRAM branches.

## Progress log

### 2026-12-25 — source review and P1 implementation

- Confirmed in `PlanBuilder::Finish()` that a new unique read is appended using its current vector index as `flat_offset`; equivalent reads reuse the existing slot and do not append another entry.
- Confirmed this is the only `srt_reads.push_back` site in the SRT plan builder.
- Confirmed `SrtTraceSession::FlatBuffer()` currently resizes to the number of reads, then performs an indexed scatter through `srt_reads[i].flat_offset`.
- **P1 implementation started:** replace that scatter with sequential writes, relying on the verified dense-slot invariant. The resolved trace result value and fallback behavior remain unchanged.
- Implemented in commit `5fa1d329062b6e720d4aaa9f42d67162535049bc`: trace replay now writes `flat[i]` sequentially instead of loading `flat_offset` and scattering. The plan-builder comment records why the invariant holds.
- Pending: compile/CI validation, inspect diff, then same-scene runtime comparison. No performance gain is claimed yet.

### 2026-12-25 — P2 implementation (unvalidated)

- Reviewed the full `SrtTraceSession::RunOps()` switch. Before this change, every replayed operation loaded `m_walkers[op.walker]` before dispatch, including simple operations that only use already-resolved operands or the flat-run stash.
- Changed walker access to lazy resolution inside only the cases that need it (`Pure`, `UserData`, `ShaderBase`, `RawRead` and `FlatRun`). `Pass`, `Extract`, `AddCarryExtract`, `Select` and `FlatMember` no longer perform that lookup.
- Commit: `ecfc431a63b71eae94b6bfd064877ec14c448e50`.
- Correctness rationale: each switch arm accesses only the state it already used; operations that require a walker still resolve the same `op.walker` entry before use. No guest-memory, guard, result, or trace ordering semantics were changed.
- Pending: compile/CI validation and same-scene runtime comparison. No performance gain is claimed.

### 2026-12-25 — P3 implementation (unvalidated)

- Source review confirmed `FindActiveSources()` returns `std::span<const uint8_t>` and the materialization caller only reads the mask. During trace serving, the selected trace remains unchanged for the duration of the refresh.
- Replaced the successful trace path's copy into `walker.m_scratch.active_sources` with a read-only `std::span` over `m_trace->actives`. Fallback and recording paths are unchanged.
- Commit: `0aa342da1e2bee9c17d22513b8e7419924ca312e`.
- Safety boundary: only the successful trace-hit path borrows trace-owned storage; guard mismatch and fallback still build the mask in walker scratch. No trace vector is modified while the span is consumed.
- Pending: compile/CI validation, correctness validation, and same-scene runtime comparison. No performance gain is claimed.

### 2026-12-25 — priority/dependency clarification

- Clarified that the numbered priorities are the default order, while genuine technical dependencies may change implementation order and must be recorded explicitly.
- P1–P3 are grouped as independent, narrow changes on the measured hot SRT trace path. None is a correctness prerequisite for another. They should now be validated as a group before starting P4.
- P1–P3 code changes are implemented; their profiling follow-ups are tracked separately from build/correctness/runtime validation. No performance gain is claimed for any of P1–P3.

### 2026-12-26 — progress-state clarification

- Reworked P2 and P3 so implementation, validation and follow-up investigation are visibly separate.
- Their implementation checkboxes now describe only completed code changes; the remaining validation checkbox covers build, correctness and same-scene runtime comparison.
- Profiling and design questions remain open under explicitly labelled follow-up investigation sections. They are not presented as missing steps needed to finish the already-implemented code changes.

### 2026-12-26 — P4 flat-run memo-index reuse (unvalidated)

- Continued with P4 before validating P1–P3 at the user's explicit request: the first test showed no apparent improvement, and the user preferred continuing implementation over waiting for more measurements.
- In `EvaluateFlatRun()`, the candidate-member loop already resolved each member's memo index to check whether the slot had been evaluated or was in progress. The successful-run publication loop then called `FlatReadInstruction()` again for the same member solely to recover that same index.
- Retained those indices in a fixed-size `std::array<uint32_t, MaxFlatReadRun>` and reused them when publishing the returned values. The maximum run length is already bounded by `MaxFlatReadRun`; member zero uses the index resolved before run construction.
- The memory read, run eligibility, memo-generation checks, page boundary, clean-backing probe, failed-probe scalar fallback, trace recording and flat-buffer writes are unchanged.
- Commit: `f5991d78adfe5d675cec9f7e137b21fdd138cc1f`.
- Pending: build/CI, correctness validation and same-scene runtime comparison. No performance gain is claimed.

## Change log template

For each experiment, record: commit, exact workload/scene, build result, correctness result, before/after FPS and MatStats, phase timings, and whether the change is kept or reverted.


### 2026-12-26 — user runtime feedback on P1–P4

- The user ran the P1–P3 build and reported that it ran but showed no noticeable improvement.
- After P4 was added, the user tested that build as well and again reported no improvement.
- Record these as negative practical results; do not describe the changes as performance wins.
- P1–P4 remain implemented. The user-run tests establish that the builds ran in the tested setup, but they do not replace formal correctness coverage or isolate the contribution of each change.
- P5 and P6 currently contain investigation prompts (measure/inspect/consider), not concrete source-level optimizations. Do not convert them into unchecked implementation tasks or make speculative hot-path changes merely to clear the list. Select a P5/P6 code change only when source inspection identifies a semantics-preserving reduction with a credible target.


### 2026-12-26 — P7 SRT trace replay: first concrete source investigation

- Confirmed the high trace serve ratio is not equivalent to bypassing materialization work: successful trace hits still execute `RunOps()` over recorded operations.
- `RunOps()` performs, for every operation, a loop over up to five operands and resolves each reference through either the replay values array or the immediates vector, then dispatches a `SrtTraceOp::Kind` switch.
- `Pure` operations perform a second opcode dispatch through `EvaluateInstWithOperands()` using the recorded `Inst*`. This is a credible target for a compact predecoded/specialized replay format.
- `RawRead` and `FlatRun` contain guest-memory and clean-backing semantics; optimizing these requires separate measurement and cannot be treated as ordinary arithmetic dispatch.
- The current implementation does not expose per-kind op counts or replay time, so the exact dominant cost is not yet known. Next step is targeted, opt-in instrumentation under `KYTY_SRT_TRACE_STATS`, followed by a measured decision between operand predecode, common-op fusion, and `Pure` specialization.
- No hot-path behavior changed in this investigation. No performance gain is claimed.


### 2026-12-26 — P7 opt-in replay instrumentation

- Added counters for each of the ten `SrtTraceOp::Kind` values, operand references, immediate operands, `RunOps()` invocation count and aggregate `RunOps()` elapsed nanoseconds.
- Output is emitted with the existing SRT trace statistics and is inactive unless `KYTY_SRT_TRACE_STATS` or verify mode enables trace statistics.
- Instrumentation aggregates counters locally within each `RunOps()` invocation and publishes them after the run (including guard-failure exits), avoiding an atomic increment for every individual operation.
- Implementation commit: `f73aa10b250fa86e9921e988e1b2a70dcb05768f` (includes counter-scope and all guard-exit flush fixes).
- Pending: compile/CI validation for the final source commit and a user capture with `KYTY_SRT_TRACE_STATS=1`. Use op-kind mix and average replay time to select the first optimization; do not infer a dominant cost from source shape alone.

- Follow-up correctness review: ensured replay counters are flushed on every guard-failure exit as well as successful completion (commit `f73aa10b250fa86e9921e988e1b2a70dcb05768f`).


### 2026-12-26 — P7 first instrumented game-log analysis

Source: `tests/game_logs/hybrid-run.out.log` (blob SHA `5212a49e3d7a8a066f46b0e1193f2c4b31c3f39f`).

- Four cumulative replay snapshots reached **201,595,489 RunOps calls** and **2,357,676,216 replayed operations** (about **11.7 ops per call**).
- Latest cumulative operation mix:
  - `Pass`: 786,417,864 (**33.4%**)
  - `FlatMember`: 579,862,991 (**24.6%**)
  - `UserData`: 408,943,796 (**17.3%**)
  - `Pure`: 282,266,884 (**12.0%**)
  - `RawRead`: 129,295,056 (**5.5%**)
  - `FlatRun`: 131,046,500 (**5.6%**)
  - remaining kinds together: about **1.6%**
- `Pass` + `FlatMember` account for about **58%** of replayed operations. These are simple data movement operations, not expensive guest-memory reads. This is the strongest concrete structural target so far.
- `FlatMember` ops are emitted directly after a `FlatRun` by `CloseFlat()`; each member only copies `stash[param]` into its corresponding replay value. A promising optimization is to consume the validated contiguous member sequence inside the `FlatRun` handler and bulk-populate `values[]`, skipping the generic per-op interpreter path for those members. The optimization must preserve the exact op/value indices and only take the fast path when the complete member sequence is inside the current `RunOps(end)` range.
- `Pass` ops each forward one already-resolved operand. They are another high-frequency target, but likely lower leverage per operation than eliminating the generic loop/dispatch for FlatMember runs.
- The current log prints replay average rounded to **0.1 µs** (`0.2 us`), too coarse to compare small changes. Next instrumentation output should include aggregate replay milliseconds and integer average nanoseconds.
- Important limitation: counters are cumulative operation counts, not per-kind elapsed times. The histogram proves frequency, not per-kind CPU cost. No optimization gain is claimed from counts alone.

- Follow-up instrumentation precision: replay output now reports aggregate `RunOps()` CPU milliseconds and integer average nanoseconds per call instead of rounding the average to 0.1 µs (code commit `09d63b64097fe3f3dd565132b0aef2f05f093483`). The next log can therefore establish a more useful baseline for before/after comparisons.


### 2026-12-26 — P7 first replay fast paths implemented

- Implemented both high-frequency data-movement optimizations in `SrtTraceSession::RunOps()` (commit `2deae9f52bd46dda88bf4482ca7e68aaf8da9469`):
  1. **Pass fast path:** resolve its single recorded ref and write the replay value directly, bypassing the temporary operand array, lazy walker lambda and kind switch. Operand/immediate profiling counters are still updated exactly as before.
  2. **FlatRun/FlatMember folding:** after a successful FlatRun read, validate that the next `words - 1` operations are the expected contiguous FlatMember sequence (same walker and ascending member params) and that the entire sequence lies within this `RunOps(end)` range. If valid, publish all member values from `stash[]` and advance the loop over them. If any check fails or the range ends early, the existing generic path remains in use.
- Standalone FlatMember also has a direct-copy fast path for split/fallback sequences.
- The profiling histogram remains consistent: folded members are added to the FlatMember kind counter; Pass refs remain included in operand/immediate totals.
- No guest read, address calculation, clean-backing probe, guard, or trace recording semantics were changed.
- **Status:** source changes committed and pushed to the experimental branch. Build/CI and runtime correctness/performance validation are pending. No speedup is claimed until the new build is tested against the same scene and the new nanosecond replay timing is captured.
