# Incremental draw-state optimization

Branch: `perf/incremental-draw-state-u60`
Base: `ci/linux-release/u59-windows-20261118-int22`

Goal: reduce CPU work per visible draw in high-object-count scenes and improve frame-time lows. Frame limiting is explicitly out of scope. Preserve guest command order and rendering semantics; no broad renderer rewrite.

## Sprint 1 — Mutation-aware context key reuse

- [x] Audit the `HW::Context` mutation boundary: all 101 `Set*` methods and `Reset()` invalidate one conservative context revision.
- [x] Cache only the raw context-byte hash used by `DrawRun::StructureKey()`; keep normalized user config, shader identities, and descriptor words per draw.
- [x] Warm the cache on the live context in `Engine::FillSlot()` before copying it into the per-draw `RegisterSnapshot`. This is essential: warming only the worker snapshot would not benefit the next draw.
- [x] Keep the original XXH3 algorithm and seed; the cached value is reused only while the context revision is unchanged.
- [ ] Compile and compare the same high-object-count vista scene. The optimization is not considered validated until the Windows build and runtime comparison succeed.
- Safety: all setters conservatively invalidate, even when writing an unchanged value. No cache is shared across unrelated contexts, and no DrawRun compatibility predicate or guest command ordering changes.

## Sprint 2 — Binding/state diff fast paths

- Trace repeated pipeline, descriptor, vertex/index-buffer and dynamic-state preparation in `RenderExecutor::ExecutePreparedDraw()`.
- Reuse existing state shadows and binding-plan results where their validity predicates already prove equivalence.
- Avoid changing resource lifetime, alias checks, attachment transitions, or guest-visible ordering.
- Exit criteria: each skipped operation has an explicit invalidation condition and a serial/reference fallback.

## Sprint 3 — Commit-path cost and batching

- Revisit remaining serial per-draw work after Sprint 1/2.
- Look for bounded batching opportunities in preparation/recording without reordering guest commands.
- Change only one measured cost at a time; no speculative MDI conversion.

## Validation and delivery

- Windows GitHub Actions is the sole build; do not ask for a duplicate local build.
- The workflow must publish `kyty_gpu.dll` and the ZIP package as a GitHub Release for each successful branch build.
- No unit-test build/run in this workflow, per project preference. Keep existing tests in the repository.
- Runtime comparison uses the same high-object-count vista scene, same settings, frame limiter disabled for measurement, and uninstrumented normal logging.
- Compare average FPS plus frame-time distribution (especially p50, p90, p99 / 10% lows), not peak FPS alone.
- A build is ready for user testing only after the Actions build and Release upload both succeed.

## Current investigation

`DrawRun::StructureKey()` currently hashes the full `HW::Context`, normalized `HW::UserConfig`, shader program pointers/flags, and prepared image/sampler descriptor words. It runs during draw preparation, not in the serial commit path.

`HW::Context` is copied into register snapshots and exposes many setter methods, while the key-relevant fields are grouped by `VisitKeyDiagParts()`. There was no existing shared mutation epoch covering those fields. Sprint 1 adds a conservative revision to `HW::Context`, invalidated by every `Set*` method and `Reset()`. `Engine::FillSlot()` warms the raw context hash on the live context before copying it into the slot snapshot, allowing unchanged context state to reuse the hash across subsequent draws. The user-config normalization, shader pointers/flags, and descriptor words remain per-draw. This changes neither DrawRun's equality semantics nor its continuation checks; compile/runtime validation is pending.
