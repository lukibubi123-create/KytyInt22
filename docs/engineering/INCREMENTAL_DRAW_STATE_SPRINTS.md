# Incremental draw-state optimization

Branch: `perf/incremental-draw-state-u60`
Base: `ci/linux-release/u59-windows-20261118-int22`

Goal: reduce CPU work per visible draw in high-object-count scenes and improve frame-time lows. Frame limiting is explicitly out of scope. Preserve guest command order and rendering semantics; no broad renderer rewrite.

## Sprint 1 — Mutation-aware context key reuse

- [x] Audit the `HW::Context` mutation boundary: all 101 `Set*` methods and `Reset()` invalidate one conservative context revision.
- [x] Cache only the raw context-byte hash used by `DrawRun::StructureKey()`; keep normalized user config, shader identities, and descriptor words per draw.
- [x] Warm the cache on the live context in `Engine::FillSlot()` before copying it into the per-draw `RegisterSnapshot`. This is essential: warming only the worker snapshot would not benefit the next draw.
- [x] Keep the original XXH3 algorithm and seed; the cached value is reused only while the context revision is unchanged.
- [x] Windows Release build succeeded in Actions run #137, including DLL packaging and GitHub Release publication.
- [x] User runtime-tested the DLL in the high-object-count vista scene and reported a strong improvement. No before/after FPS or frame-time capture was supplied, so this is a positive qualitative validation rather than a quantified benchmark.
- Safety: all setters conservatively invalidate, even when writing an unchanged value. No cache is shared across unrelated contexts, and no DrawRun compatibility predicate or guest command ordering changes.

## Sprint 2 — Binding/state diff fast paths (branch: `perf/binding-state-diff-u61`)

- [x] Inspect the command-buffer binding path and its existing `DrawEncode::Shadow`.
- [x] Add an exact shadow for the 32 vertex-buffer binding slots. Each slot tracks the Vulkan buffer handle, offset, and guest descriptor bound (`size`).
- [x] Skip `vkCmdBindVertexBuffers2` only when every requested slot is already valid and bit-for-bit equal. A changed slot still emits the full requested prefix, preserving the existing command semantics.
- [x] Preserve Vulkan's per-slot behavior when a later draw uses fewer vertex buffers: higher slots remain untouched in both Vulkan and the shadow, and are checked if a later draw uses them again.
- [x] Reset the shadow at command-buffer begin; share it with the existing encode-offload path and include it in offload verify comparisons.
- [ ] Windows Actions build + Release publication and same-scene runtime comparison pending.
- Safety: no guest state is reordered; no resource lookup, lifetime, alias, barrier, descriptor, or attachment rules change. The fast path compares only Vulkan binding identity/offset/size and uses the existing command-buffer-owned shadow. It is gated by the existing renderer-batch dedup flag.


## Sprint 3 — Commit-path cost and bounded batching

- Revisit remaining serial per-draw work after Sprint 1/2.
- Determine whether command recording or commit-side validation remains the scaling limit.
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

`HW::Context` is copied into register snapshots and exposes many setter methods, while the key-relevant fields are grouped by `VisitKeyDiagParts()`. There was no existing shared mutation epoch covering those fields. Sprint 1 adds a conservative revision to `HW::Context`, invalidated by every `Set*` method and `Reset()`. `Engine::FillSlot()` warms the raw context hash on the live context before copying it into the slot snapshot, allowing unchanged context state to reuse the hash across subsequent draws. The user-config normalization, shader pointers/flags, and descriptor words remain per-draw. This changes neither DrawRun's equality semantics nor its continuation checks.

### Sprint 1 outcome (2026-12-21)

- Windows GitHub Actions run #137 succeeded: [workflow run](https://github.com/lukibubi123-create/KytyInt22/actions/runs/50862000138).
- The workflow completed `Build kyty_emulator`, `Build kyty_gpu.dll`, package preparation, and `Publish GitHub release` successfully.
- User tested the resulting DLL and reported a **strong improvement** in the previously CPU-heavy high-object-count vista scene. The exact numerical uplift and frame-time percentiles were not captured; treat the result as a strong qualitative confirmation, not a measured percentage.
- The tested branch `perf/incremental-draw-state-u60` is intentionally kept unchanged as the known-good Sprint 1 checkpoint.
- Follow-up work starts on `perf/binding-state-diff-u61`, branched from that checkpoint.
