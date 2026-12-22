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
- [x] Windows Actions build #138 succeeded, including `kyty_emulator`, `kyty_gpu.dll`, package preparation, and GitHub Release publication. [Workflow run](https://github.com/lukibubi123-create/KytyInt22/actions/runs/50881921758).
- [x] User runtime-tested the Sprint 2 DLL and reported another small improvement. The high-object-count vista scene is now very close to a stable 60 FPS; a few remaining edge cases still cause dips. No numerical frame-time capture was supplied, so this remains qualitative validation.
- [x] Recorded visual artifact accepted for now: when AstroBot runs through tall grass or bushes, a small black spot briefly flickers on the path he just crossed for approximately 1–2 frames.
- [ ] Compare the grass/bush artifact against the earlier known-good Sprint 1 branch (`perf/incremental-draw-state-u60`) to determine whether it was already present there. Until that A/B check is done, do not attribute the artifact to Sprint 2.
- Decision: keep the minor visual artifact documented and tolerated for now; prioritize stability/performance work, but do not silently treat the visual comparison as resolved.
- Safety: no guest state is reordered; no resource lookup, lifetime, alias, barrier, descriptor, or attachment rules change. The fast path compares only Vulkan binding identity/offset/size and uses the existing command-buffer-owned shadow. It is gated by the existing renderer-batch dedup flag.


## Sprint 3 — Commit-path cost and bounded batching (branch: `perf/commit-path-optimization-u62`)

- This branch was created from the fully tested Sprint 2 branch `perf/binding-state-diff-u61` after recording its runtime result. Sprint 2 remains an immutable known-good checkpoint; all new optimization work starts here.
- [x] First narrow fast path: exact index-buffer binding shadow in `DrawEncode::Shadow`.
- [x] Track index buffer handle, offset and index type for the current command buffer; skip `vkCmdBindIndexBuffer` only when all three match and renderer-batch dedup is enabled.
- [x] Share the shadow with the encode-offload path and include it in offload verification; reset validity at command-buffer begin.
- [ ] Windows Actions build + Release publication and same-scene runtime comparison pending.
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


### Sprint 2 runtime outcome and visual note (2026-12-21)

- GitHub Actions run #138 succeeded for commit `f79f0d1caf5d60b310a14b151aad10d81aff0946`: emulator build, DLL build, release package preparation, and GitHub Release publication all completed successfully. [Workflow run](https://github.com/lukibubi123-create/KytyInt22/actions/runs/50881921758).
- User tested the published Sprint 2 DLL and reported a further, smaller performance improvement. In the previously CPU-heavy vista scene, performance is now close to a stable 60 FPS, with a few remaining intermittent edge-case dips. This is a qualitative report; no numerical frame-time distribution was captured.
- **Known minor visual artifact (accepted for now):** when AstroBot moves through tall grass or bushes, a small black spot briefly appears on the path he has just crossed and flickers for about 1–2 frames.
- **Attribution unresolved:** compare the same traversal against the earlier Sprint 1 known-good branch, `perf/incremental-draw-state-u60`, to establish whether the artifact was already present before Sprint 2. Do not assume Sprint 2 introduced it until that comparison is performed.
- Current decision: tolerate and track the artifact; no visual fix is authorized by this note. Preserve the Sprint 1 branch unchanged.


### Sprint 2 checkpoint / Sprint 3 branch boundary (2026-12-21)

- Sprint 2 is a preserved checkpoint on `perf/binding-state-diff-u61`. Its source changes and the runtime-tested state are not to be amended by Sprint 3 work.
- New work continues on `perf/commit-path-optimization-u62`, created directly from `perf/binding-state-diff-u61` after the Sprint 2 runtime result and visual artifact were documented.
- The Windows Release workflow now includes the Sprint 3 branch, so successful pushes will build and publish a downloadable DLL without a local duplicate build.
- The next branch is authorized for further optimization. Keep changes isolated and incremental; retain the Sprint 1 and Sprint 2 branches as rollback checkpoints.


### Sprint 3 first change — index-buffer binding shadow (2026-12-21)

- On `perf/commit-path-optimization-u62`, the existing per-command-buffer `DrawEncode::Shadow` now tracks the index-buffer binding: Vulkan buffer handle, offset, and index type.
- `vkCmdBindIndexBuffer` is omitted only when renderer-batch dedup is enabled and all three values exactly match the binding already recorded in this command buffer. A changed binding still emits the normal command. A null prepared index buffer emits nothing and does not invalidate the previous binding, matching the existing behavior for non-indexed draws.
- The same shadow is used by inline encoding and `KYTY_ENC_OFFLOAD`; offload verification compares the index binding state too. The validity bit resets at command-buffer begin.
- This is a command-state redundancy removal only. It does not change buffer acquisition, guest memory reads, resource lifetime, barriers, index contents, draw order, or draw parameters.
- Build and runtime validation are pending. Keep Sprint 1 and Sprint 2 branches unchanged as rollback checkpoints.


### Sprint 3 runtime feedback — index-buffer binding shadow (2026-12-21)

- GitHub Actions run #144 succeeded for the Sprint 3 branch. The emulator build, DLL build, release package preparation, and GitHub Release publication all completed successfully. [Workflow run](https://github.com/lukibubi123-create/KytyInt22/actions/runs/50889504082).
- User tested the published DLL. Initial qualitative impression: the change appears to improve performance mainly in scenes that were already running well, with higher peak FPS. It has not yet demonstrated an improvement in the primary target (poor frame-time lows / demanding vistas).
- User observed occasional block-shaped visual artifacts, possibly involving textures or meshes. Their attribution is explicitly **unconfirmed**: this was a longer play session than previous tests, and the same artifacts may have existed before Sprint 3.
- Follow-up: compare the same reproducible scene and visual conditions against the Sprint 2 checkpoint (`perf/binding-state-diff-u61`). If possible, capture the artifact or note the exact location/action. Until that comparison is done, do not attribute the artifact to the index-buffer shadow and do not claim a confirmed regression.
- Decision: keep Sprint 3 isolated; do not make further rendering changes based only on this observation. Peak-FPS gains are secondary to frame-time lows and visual correctness.


## Renderer state dedup follow-up (branch: `perf/renderer-state-dedup-u63`)

Audit of the Sprint 3 base found that two of the proposed optimizations already exist and are active; duplicating them would add risk without benefit:

- **Dynamic state:** `RenderDraw` already compares viewport/scissor arrays and uses a per-command-buffer dynamic-state recorder for line width, blend constants, depth/stencil state and related dynamic raster state. Identical state is omitted; changes are emitted. This work was not duplicated.
- **Descriptor bindings:** `DrawEncode::Shadow` already tracks bound descriptor sets by bind point/layout and skips exact set rebinds when reuse is enabled. Push-descriptor updates also have a conservative content shadow with layout/shape checks. Unknown or unsupported cases take the normal Vulkan path. This work was not duplicated.

The narrow new change on U63 removes a redundant second `DrawRun::CacheContextKey(context)` call in `Engine::FillSlot()`. The live context is warmed before copying it into the slot snapshot; the cached hash and revision are copied with the context, so warming the same source context again after the copy cannot add information. The snapshot still carries the already-warmed cache. This removes one unnecessary hot-path call without changing the hash, revision, eligibility, or DrawRun equality semantics.

The serial `Engine::Commit()` path was inspected. Its remaining work includes register binding/restoration, draw execution, plan retirement and optional callbacks; no broad transformation was made because the reviewed operations have state/lifetime or ordering responsibilities. Further commit-path changes should target a separately measured redundant operation rather than combine unrelated state changes.

- [x] Audit dynamic-state dedup; already implemented in base.
- [x] Audit descriptor-set/push-descriptor dedup; already implemented in base.
- [x] Remove duplicate context-key cache warm.
- [ ] Windows Actions build + Release publication and runtime comparison pending.


## Command-recording batching (branch: `perf/command-recording-batch-u64`)

- The command stream already had a bounded publication mechanism: packets are published to the consumer in the existing 4 KiB ring publication batch, and draw/dispatch packets can wake/kick the consumer at a configurable interval.
- Previously `KYTY_RING_KICK_EVERY` defaulted to 0, which the code treats as a kick on every draw/dispatch packet. U64 changes only that default to 8. Explicit `KYTY_RING_KICK_EVERY=0` or `=1` restores every-draw kicks; `Submit`, `DrainMarker`, and producer waits still kick immediately.
- This batches producer-to-recorder handoffs/publication checks; it does **not** merge guest draws, reorder packets, merge command buffers, or change Vulkan submission boundaries. The existing ring-space wait path still forces a kick, so a full ring cannot wait indefinitely for the interval.
- The separate U63 change remains in the parent branch. U64 is a clean follow-up branch so both releases can be compared independently.
- [ ] Windows Actions build + Release publication pending.
- [ ] Runtime comparison against U63 pending; prioritize the heavy vista and frame-time lows, and watch for any new visual artifacts.


## U67 – ReBAR-capable readback staging (experimental)

- Based on the immutable U64 command-recording checkpoint.
- The existing side-readback ring and optional eager-readback ring request mapped Vulkan allocations requiring both `HOST_VISIBLE` and `DEVICE_LOCAL`, preferring `HOST_CACHED | HOST_COHERENT`. On a suitable discrete GPU this may expose VRAM to CPU reads through the driver's BAR mapping; the Vulkan flags alone do not prove physical ReBAR placement or performance.
- The side ring starts with 16 slots and grows by 16-slot chunks only when all current side slots are occupied. The two rings share one 256 MiB maximum allocation budget (the side ring has a 4096-slot safety ceiling for very small windows). The eager ring starts with 64 tracker-page slots and grows by 64-slot (4 MiB) chunks on exhaustion, up to 4096 slots, subject to the same shared 256 MiB cap. Each in-flight publication retains its exact staging chunk; no existing slot or staging allocation is moved or replaced during growth.
- Growth is strictly budgeted. Each new chunk first requests `HOST_VISIBLE | DEVICE_LOCAL`; if unavailable or over budget it falls back to mapped host memory. If that also fails, it may try an over-budget host allocation, but it never evicts textures or releases retained game resources to grow the readback pool. The pool does not reserve the 256 MiB maximum up front.
- Existing copy commands, timeline semaphore publication, host invalidation for non-coherent allocations, and readback range tracking remain unchanged. Each publication retains the exact staging chunk it uses until the backing copy completes.
- Startup log distinguishes successful `HOST_VISIBLE | DEVICE_LOCAL` placement from host fallback. The F2 standard overlay reports total allocated staging capacity and its GPU-local/host split, current/peak side and eager slot occupancy, current side/eager slot capacities, successful/failed growth chunks for both pools, cumulative slot exhaustion plus per-second overflow rate, total bytes copied (side/eager), accumulated GPU wait time, and CPU publication time (invalidate plus backing writes). The byte/time counters are session totals; slot exhaustion is a no-free-slot event, not itself a wait duration.
- Uploads, guest buffers, textures, render targets, and the general allocator are unchanged.
- [ ] Windows Actions build + Release publication pending.
- [ ] Runtime stability and VRAM-budget behavior pending; compare frame pacing and memory pressure against U64.


## U68 – Eager readback completion batching

- Based on the U67 experimental readback-pool branch; U67 remains unchanged as the comparison checkpoint.
- Eager readbacks issued while building one recording are collected and completed by one priority callback. The priority worker already waits for that recording's master timeline tick, so the batch publishes each item without repeating the same per-item master-semaphore wait. Direct guest/CP readers retain the original wait path; per-readback locking and the `done` check still arbitrate races with the batch callback.
- Pending publications now use an ordered `std::list` with a stored iterator per readback. Removing a completed publication is O(1), while issue order remains intact for `CompleteSideReadbacks()` and `CompleteAllSideReadbacks()`.
- Exact dirty byte ranges, staging invalidation, backing writes, publication tokens, tracker ownership transitions, and slot release semantics are unchanged. No readback bytes are merged or reordered.
- [ ] Windows Actions build + Release publication and runtime comparison against U67 pending.


## U69 – Eager readback pool in host memory

- Based on U68; U67 and U68 remain unchanged comparison checkpoints.
- The Eager staging chunks now request host-visible, host-cached system memory through the existing `MemoryUsage::Download` / `host_cached` allocation path. The Side readback pool remains on the U67 HOST_VISIBLE | DEVICE_LOCAL preference.
- This isolates Eager placement as the A/B variable while retaining U68 completion batching, dynamic growth, the shared 256 MiB budget, exact copy ranges, semaphore publication, and the F2 pool telemetry.
- The readback telemetry explicitly tracks staging allocations independently from the device-local placement preference, so host-backed Eager capacity remains visible in the overlay.
- [ ] Windows Actions build + Release publication and runtime comparison against U68 pending.


## U70 – Bounded BAR-backed upload staging (experimental)

- Based on U69; all earlier readback-placement and completion changes remain intact.
- The existing CPU-to-GPU upload staging ring is capped at 128 MiB for this experiment (previously 512 MiB by default). It requests mapped `HOST_VISIBLE | DEVICE_LOCAL` memory with sequential-write access, preferring host-coherent memory.
- If that allocation is unavailable or over budget, it falls back to the original mapped host-visible sequential-write system-memory allocation. The experiment never evicts guest textures or retained resources to obtain BAR memory. Larger individual uploads continue through the existing temporary-buffer path.
- Only the shared upload staging ring changes placement. The 64 MiB stream ring, upload-DMA ring, guest buffers, images, render targets, and all readback pools are unchanged.
- Startup logging reports the actual Vulkan memory type and heap for successful device-local placement, or the host-memory fallback.
- [ ] Windows Actions build + Release publication and runtime comparison against U69 pending.


## U71 – Value-aware context revisions and resource descriptor fingerprints

- Based on the runtime-tested U70 BAR upload-ring checkpoint; U70 remains unchanged.
- All 101 HW::Context setters that previously invalidated the structure-key cache unconditionally now compare the exact object representation of the destination value(s) with the incoming value(s). The context revision advances only when the bytes that would participate in the raw context hash actually change. Multi-field setters perform one combined check and advance the revision at most once. Reset() remains an unconditional invalidation.
- Comparisons use memcmp only for trivially copyable register value types. This intentionally matches the raw-byte hashing model (including float bit patterns); padding differences may still cause a conservative invalidation, never a skipped update when the hashed representation changes.
- ResourceSnapshot now carries a cached image/sampler descriptor fingerprint. The fingerprint is computed once after successful resource materialization and is copied with the snapshot through the existing resource-reuse cache. Reuse hits refresh only user_data, so the immutable image/sampler vectors keep their matching fingerprint. Failed materialization clears the validity bit before modifying the snapshot.
- DrawRun::StructureKey() consumes the cached per-stage fingerprint and retains a fallback that hashes the vectors directly when no cached fingerprint is available. The final hash composition changes from hashing each vector in sequence to chaining the per-stage fingerprints; equality/continuation predicates, resource validation, guest command order, and Vulkan state behavior are unchanged.
- This is a combined experiment: no intermediate build is required. Validate the U71 DLL against U70 in the same demanding vista and fluid scenes, focusing on frame-time lows and stability rather than peak FPS.
- [ ] Windows Actions build + Release publication and runtime comparison against U70 pending.

## U72 – Optimized resource materialization by default

- Based on the runtime-tested U71 combined checkpoint; U71 and U70 remain unchanged.
- The initial SameSnapshot() idea was rejected after tracing its call sites: it is used by DrawPrep's serial-vs-parallel verification path, not by normal runtime preparation. Optimizing it would not target the ordinary hot path.
- The actual materialization implementation already had two variants. The optimized variant reuses the destination specialization vector storage and uses a bounded hash index for deduplicating indirect-image child descriptors; the legacy variant performs linear child searches and rebuilds the specialization image vector.
- U72 makes the existing optimized variant the default. Setting KYTY_RESOURCE_MATERIALIZATION=legacy (or any explicit value other than optimized) restores the prior implementation for A/B or compatibility checks.
- Descriptor equality remains exact after hash lookup; collisions cannot merge distinct descriptors. No guest commands are reordered, no resource lifetimes or synchronization rules change, and no DrawRun key/equality semantics are modified.
- This is a targeted experiment in the real resource-materialization path, which runs for graphics and compute shader preparation. The expected benefit is workload-dependent: indirect-image-heavy shaders benefit most; ordinary shaders may see only reduced vector setup overhead.
- [ ] Windows Actions build + Release publication and runtime comparison against U71 pending.


## U73 – Hot buffer-binding memo front tier

- Based on U72; U70 remains the best runtime-tested performance checkpoint and U71/U72 remain available for comparison.
- Enables the existing 64-entry (4 KiB) hot front tier for read-buffer binding memo lookups by default. The original 2,048-entry memo remains the backing table; this is an additional locality tier, not a replacement.
- A hot entry is accepted only after the same exact virtual address/size key, memory range signature, synchronization epoch, and stream/cache structure guard checks used by the main memo. The tier mirrors complete memo certificates; generation changes clear it when the live switch is toggled. Main memo recording and all invalidation paths remain in place.
- `KYTY_CP_BINDING_HOT_MEMO=0` disables the front tier and restores the U72 behavior. No buffer contents, resource lifetimes, guest command order, or GPU synchronization rules change.
- Expected benefit depends on repeated binding-key locality; the tier may add lookup overhead when locality is poor. Validate the fluid/shatter problem scenes and frame-time lows, not just peak FPS.
- [ ] Windows Actions build + Release publication and runtime comparison against U72 pending.
