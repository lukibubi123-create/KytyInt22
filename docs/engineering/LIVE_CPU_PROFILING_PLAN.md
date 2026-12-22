# Live CPU profiling plan for high-object-count scenes

Status: U77 instrumentation branch `perf/live-frame-wait-profiler-u77`.
Known-good performance baseline: immutable U70 `perf/rebar-upload-ring-u70`. Never amend U70 or use it as a scratch branch.

## Why this work exists

The unresolved workload is the first-level long-view / many-visible-objects scene. FPS repeatedly falls to roughly 30–35. Raising resolution and enabling ray tracing costs another 10–20% FPS but leaves the drop pattern almost unchanged (roughly 35–40 vs. 30–35), suggesting a CPU-side limit, but not proving which CPU thread or phase is limiting. Total emulator CPU usage around 58–66% is not sufficient to rule in or out a serial-thread bottleneck.

Two live overlay captures from the first level showed:

- FPS around 30.8 in one scene.
- Emulator CPU around 58–66% of 16 logical threads.
- CP commit working around 800 ms/s in both captures.
- CP waiting for prep only around 6–9 ms/s.
- DrawPrep workers busy around 1.6–2.4 core-seconds/s; worker spin around 0.47–0.53 core-seconds/s; park time is not CPU consumption.
- Sequencer spin around 0.68–0.79 core-seconds/s; recorder spin around 0.48–0.56 core-seconds/s.
- Existing overlay's Guest GPU / compile figure was around 32.6 ms/frame at 30.8 FPS, approximately one CPU core of GPU-thread time. This is a strong candidate, not yet proof of the root cause.
- CPU waiting on GPU includes Present pacing and must not be interpreted as pure GPU stall.

Units: 1,000 ms/s is one fully occupied CPU core. Concurrent thread times are additive. Nested phase counters overlap and must not be summed.

## U75 / U76 instrumentation

- U75 added live CP/DrawPrep/Sequencer/Recorder CPU work and wait counters.
- U76 added GPU-thread TSC scopes for PM4 packet handling, CP op execution, page-fault handling, writeback waits, and scheduler waits.
- These GPU-thread phase values are inclusive: packet and op phases can nest; page faults and waits can occur inside an op. They are attribution aids, not an additive frame budget.

## U77 additions

- Reuse the existing `Profiler::ScopedFrameWait` instrumentation without requiring Tracy or environment switches, gated only by the detailed performance overlay.
- Display live deltas in ms/s for existing CPU wait/work scopes: read-memory, resource materialization, driver submit, shader/pipeline creation, texture upload, DrawPrep join/helper, CP recorder drain/ring-full, and GPU wait reasons (drain, occlusion, stream wrap, unmap/predication, GDS/side-copy, other).
- Display GPU timeline busy/idle/starved separately. These are GPU timeline spans, not CPU work. Calibrated timestamp support may be required for some GPU timing categories.
- Existing scopes are nested. Do not add them together. A row is attribution, not an exclusive partition.
- Overlay-only collection does not require `KYTY_PROFILE_FRAMES_ONLY`, `KYTY_PROFILE_AGGREGATES`, or a Tracy connection.
- No scheduler, spin, or submission behavior is changed in U77. This branch is measurement-only.

## Larp architecture research to guide interpretation

Repository reviewed: https://github.com/larp-more-better/larp-more-better

Only broad architecture ideas are relevant; do not port title-specific fixes:
1. Phase-aware worker spin/park policy and precise wake-up based on published work.
2. Safe CPU/GPU submission pipelining: submit an already-safe batch while the CPU prepares later work, preserving ordering and resource lifetime.
3. Background preparation/reclamation of allocators/resources to keep those tasks out of critical submission paths.
4. Per-frame attribution of thread work, waits, submit latency and GPU timeline gaps.

Larp is a Windows compatibility layer for Xbox Series GDK titles and generally uses D3D12. Kyty has different guest API and Vulkan semantics; borrow principles, not code or Xbox-specific assumptions.

## Profiling protocol

1. Build and test U77 against the same game build and same scene as the previous captures.
2. Reach the repeatable first-level vista / high-object-count scene. Let it settle for at least 60 seconds after entering the scene; capture several overlay samples while FPS is in the 30–35 range.
3. Capture a second sample in a lighter scene in the same level as a control.
4. Record the complete CPU work/wait overlay, FPS/1% low, CPU usage, GPU timeline busy/idle/starved, and GPU wait reason rows. Do not enable heavy CommitStats or verbose logs during this pass.
5. Compare high-load and control scene values. Look for:
   - high exclusive-like GPU-thread op work after accounting for nested subphases;
   - large ReadMemory / ResourceMaterialization / TextureUpload scopes;
   - actual MasterSemaphore wait reasons (not the aggregate CPU waiting on GPU row);
   - high DriverSubmit or CP recorder ring/drain time;
   - GPU idle/starved time correlated with CPU submission delays;
   - high spin while no useful work is being published.
6. Only after the profile points to a cause, make one isolated experiment on a new branch from U70. Keep U70 and prior checkpoints immutable. Compare frame-time lows and the same scene, not peak FPS alone.

## Next implementation candidates — do not implement before profiling

- Phase-aware spin/park policy for sequencer and recorder, only if wait/spin measurements show wasteful active waiting. Preserve latency-sensitive short waits and avoid globally disabling spin.
- Safe submission pipelining / earlier partial submit, only if GPU idle/starved intervals correlate with CPU command preparation and the command/resource ordering audit proves a safe split point.
- Background allocator preparation/reclamation, only if allocation/destruction appears in the measured critical path or hitch activity.
- Resource resolution/readback changes, only if corresponding live wait scopes are high.

## Guardrails

- No frame limiter changes.
- No speculative bulk optimization or title-specific patch porting.
- No changes to U70.
- Preserve exact guest command ordering, resource lifetimes, memory visibility, fences, and readback semantics.
- Do not interpret total CPU percentage as proof that no CPU bottleneck exists.
- Do not interpret GPU utilization or CPU waiting-on-GPU alone as proof of GPU-bound behavior.
- Keep diagnostic overhead low and overlay-gated.
