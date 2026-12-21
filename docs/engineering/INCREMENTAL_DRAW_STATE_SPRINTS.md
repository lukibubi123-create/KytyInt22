# Incremental draw-state optimization

Branch: `perf/incremental-draw-state-u60`
Base: `ci/linux-release/u59-windows-20261118-int22`

Goal: reduce CPU work per visible draw in high-object-count scenes and improve frame-time lows. Frame limiting is explicitly out of scope. Preserve guest command order and rendering semantics; no broad renderer rewrite.

## Sprint 1 — Mutation-aware context key reuse

- Audit every mutation path for the fields currently included by `DrawRun::StructureKey()`.
- Introduce the smallest reliable invalidation/revision mechanism at the existing `HW::Context` mutation boundary.
- Reuse the context portion of the structure key while that context state is unchanged; keep per-draw user-config normalization, shader-program identity, and descriptor words in the key.
- Preserve the existing key as a verification/reference path during development.
- Do not cache across independently mutable contexts or infer equality from a hash alone.
- Exit criteria: complete setter/mutation coverage, no stale-key path in static review, compile success, and same-scene runtime comparison. If coverage cannot be proven without touching broad register plumbing, stop and choose a narrower target.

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

`HW::Context` is copied into register snapshots and exposes many setter methods, while the key-relevant fields are grouped by `VisitKeyDiagParts()`. There is no existing shared mutation epoch covering those fields. A cached hash is therefore unsafe until all mutation paths are covered. Sprint 1 begins with that audit; no hash cache is enabled by this planning commit.
