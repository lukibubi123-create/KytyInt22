# Draw/Commit CPU review

Branch: `ci/linux-release/u59-windows-20261118-int22`

Scope: static review of the normal draw-preparation, certificate-validation, command-processor commit, and submission paths. No performance claim is considered proven without an uninstrumented runtime comparison.

## Checklist

- [x] Identify the per-draw statistics-summary call path in `Engine::Commit`; it was disabled in commit `6370ee3`, with no runtime improvement reported.
- [x] Trace the default draw-prep certificate mode and its coherence-log validation path.
- [ ] Verify the correctness invariants of `Coherence::Summary` against `Coherence::Log::Check`, including wraparound, wide ranges, universe entries, and concurrent publication.
- [x] Trace read-set construction, sorting/coalescing, and certificate-range generation costs.
- [ ] Trace successful prepared-draw validation through binding-plan application and the ordinary draw/dispatch path.
- [ ] Inspect command-processor sequencing, window draining, and submission batching for per-draw synchronization or redundant work.
- [ ] Review memory/coherence bookkeeping costs on the producer side that scale with draw count.
- [ ] Record findings with file/function references and classify confidence (confirmed / plausible / needs runtime proof).
- [x] Make only narrowly justified changes; preserve a clean revert path.
- [ ] Build/test status: pending local Windows build and in-game comparison.

## Findings so far

### F-01 — Repeated coherence-log scans are a concrete CPU cost (plausible high-value optimization)

In `drawPrep.cpp`, `CertificateHolds()` defaults to log certificates. Unless `KYTY_CERT_LOG_SUMMARY` is enabled, every prepared draw calls `Coherence::g_log.Check(prepared.coherence_generation, Coherence::Generation(), cert_ranges, ...)`. The log check iterates generations in the preparation-to-commit interval and tests each transition against the certificate ranges. With a deep preparation window, the same log entries can be revisited by multiple commits.

The source itself documents the repeated-walk cost and an existing summary optimization. `Coherence::Summary` ingests each log entry once into a sparse 64-KiB-block table; a clean summary result avoids the exact log walk, while uncertain intervals fall back to the exact check. The optimization is currently opt-in (default off).

Status: strong candidate, not yet proven to explain the user's observed frame-time loss. Before changing the default, finish the correctness audit of summary ingestion/publication and fallback behavior.

### F-02 — Read-set construction sorted every draw even when reads arrive in address order (confirmed code path; optimization enabled)

`ReadSet::Finish()` builds an index array, checks whether reads are already sorted, and otherwise sorts and merges them. The existing `KYTY_DRAW_PREP_LEAN=r` implementation performs the same merge online as reads arrive in address order; when the order breaks it switches back to the ordinary path. It preserves the same limits, coalescing rules, overlap-byte consistency checks, and final certificate ranges. `TestReadSetLeanMatchesPlain()` compares the online and ordinary paths across randomized inputs, including the fallback to the ordinary path.

Change: unset `KYTY_DRAW_PREP_LEAN` now enables `r|c` by default. `r` removes the per-draw sort when reads arrive in address order; it falls back to the ordinary path when they do not. `c` reserves two worker slots per claim-counter update when at least four are unclaimed, reducing contention without changing retirement order. Explicit `KYTY_DRAW_PREP_LEAN=0` still disables both; `d` (shader digest cache) remains opt-in.

Coverage: `TestReadSetLeanMatchesPlain()` checks equivalence of the read-set path; `TestWindowConcurrent(..., batch=2/4)` checks exactly-once preparation and in-order retirement under batched claims.

Commits: `8405b83` (read-set default), `3f0daf6` (batched claims default), `a0e8f56` (header documentation).

Status: static review only; not yet compiled or runtime-compared on the Windows game build.
