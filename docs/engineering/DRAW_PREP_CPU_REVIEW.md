# Draw/Commit CPU review

Branch: `ci/linux-release/u59-windows-20261118-int22`

Scope: static review of the normal draw-preparation, certificate-validation, command-processor commit, and submission paths. No performance claim is considered proven without an uninstrumented runtime comparison.

## Checklist

- [x] Identify the per-draw statistics-summary call path in `Engine::Commit`; it was disabled in commit `6370ee3`, with no runtime improvement reported.
- [x] Trace the default draw-prep certificate mode and its coherence-log validation path.
- [ ] Verify the correctness invariants of `Coherence::Summary` against `Coherence::Log::Check`, including wraparound, wide ranges, universe entries, and concurrent publication.
- [ ] Trace read-set construction, sorting/coalescing, and certificate-range generation costs.
- [ ] Trace successful prepared-draw validation through binding-plan application and the ordinary draw/dispatch path.
- [ ] Inspect command-processor sequencing, window draining, and submission batching for per-draw synchronization or redundant work.
- [ ] Review memory/coherence bookkeeping costs on the producer side that scale with draw count.
- [ ] Record findings with file/function references and classify confidence (confirmed / plausible / needs runtime proof).
- [ ] Make only narrowly justified changes; preserve a clean revert path.
- [ ] Build/test status: pending local Windows build and in-game comparison.

## Findings so far

### F-01 — Repeated coherence-log scans are a concrete CPU cost (plausible high-value optimization)

In `drawPrep.cpp`, `CertificateHolds()` defaults to log certificates. Unless `KYTY_CERT_LOG_SUMMARY` is enabled, every prepared draw calls `Coherence::g_log.Check(prepared.coherence_generation, Coherence::Generation(), cert_ranges, ...)`. The log check iterates generations in the preparation-to-commit interval and tests each transition against the certificate ranges. With a deep preparation window, the same log entries can be revisited by multiple commits.

The source itself documents the repeated-walk cost and an existing summary optimization. `Coherence::Summary` ingests each log entry once into a sparse 64-KiB-block table; a clean summary result avoids the exact log walk, while uncertain intervals fall back to the exact check. The optimization is currently opt-in (default off).

Status: strong candidate, not yet proven to explain the user's observed frame-time loss. Before changing the default, finish the correctness audit of summary ingestion/publication and fallback behavior.
