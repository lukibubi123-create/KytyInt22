# Guest backing alias coherence

## Status

Research design for the `research/memory-residency` branch. This document defines
correctness requirements and an implementation sequence; it does not change runtime
behavior.

## Architectural decision

Guest virtual addresses remain the identity used by resource registration, buffer and
texture cache lookup, and GPU resource tracking. Physical/backing identity is an
additional coherence key, used to connect virtual views that refer to overlapping bytes
of the same backing allocation.

A resource is not promoted into a separate "normal" memory path. Regular Guest memory
operations belong to the central memory-management path from the outset. Fault handling
remains a safety/compatibility fallback, not a peer operating mode.

## Required invariants

1. **Backing-byte identity:** if two mapped Guest virtual ranges refer to the same
   backing bytes, CPU/GPU coherence state for those bytes must not diverge between views.
2. **Virtual resource identity:** Buffer, Texture, and BDA resources keep their virtual
   address identity and existing resource-specific metadata.
3. **Alias-wide ownership:** GPU ownership and pending readback state must be observed
   through every alias before a CPU write can overwrite the shared backing bytes.
4. **Alias-wide CPU visibility:** a CPU write through any view must invalidate or dirty
   every GPU resource view whose contents depend on the written backing bytes.
5. **No false coupling:** unrelated backing ranges must not share dirty or ownership state.
   Propagation is limited to the exact overlapping backing-byte interval, then expanded
   only to the granularity required by each tracker.
6. **Lifetime safety:** mapping/unmapping and alias membership changes must be
   serialized against coherence operations so a stale view cannot be updated after unmap
   or a newly created view cannot miss an in-flight mutation.
7. **Normal-path completeness:** ordinary writes and GPU ownership transitions must use
   this model directly. Fault handling may repair or report exceptional gaps, but must
   not be required for correctness of known, supported mapping classes.

## Existing Kyty structure

- `PhysicalMemory::Map` records each direct-memory view in `m_mappings`, including
  its Guest virtual range and physical backing range.
- `PhysicalMemory::FindMappings` can enumerate and clip all virtual mappings that
  overlap a physical interval. It is currently used by direct-memory release to remove
  all affected views.
- `MapDirectMemory` maps views through the shared Guest backing store; its source comment
  explicitly rejects anonymous fallbacks because they would break aliasing.
- `RenderContext::MapMemory` registers GPU-visible Guest virtual ranges.
- Buffer/Texture caches and `MemoryTracker` currently operate on virtual ranges.
- `MemoryTracker::NotifyCpuMutation`, `TakeDirtiedRanges`, mutation epochs, and hot-page
  handling are coupled to CPU-dirty transitions. Any new dirty source must publish into
  these mechanisms or replace them coherently.
- `RenderContext::HandleFault` invalidates both caches for the faulting virtual address.
  It is not, by itself, an alias-wide coherence operation.

## Proposed state model

Keep two related layers:

### Virtual resource layer

Owns resource-specific facts:
- Guest VA range and resource identity;
- Buffer/Texture format, usage, and cache metadata;
- resource-specific upload/readback scheduling;
- per-view host protection and mapping lifetime.

### Backing coherence layer

Owns facts that must agree for the same backing bytes:
- backing allocation identity and byte offset;
- alias-view membership and clipped overlap intervals;
- CPU mutation generation / dirty publication;
- GPU ownership and pending readback state, at the backing-byte granularity
  required by the guest memory model.

The backing layer should not become a universal replacement for resource lookup. It
provides the shared coherence relation; virtual resources remain the consumers.

## Synchronization requirements

A CPU write is safe only after all overlapping GPU-owned backing intervals have been
resolved according to the existing readback rules. After the write, the mutation must be
published to every affected virtual resource/tracker before those resources can be used
again.

A dirty harvest that happens after a write (for example Linux asynchronous UFFD-WP plus
PAGEMAP_SCAN) can report the mutation, but cannot by itself perform a required
pre-write readback. GPU-owned pages therefore need a protection/ownership mechanism that
still prevents an unsafe CPU overwrite. Async dirty harvesting is an optimization for
ordinary CPU-dirty detection, not a replacement for ownership enforcement.

For hot pages, where the current tracker deliberately permits writes without repeated
faults, the backing mutation generation must still advance or the hot backing interval
must be re-examined before GPU reuse. Existing BDA hot-page semantics must remain valid.

## Implementation sequence

1. **Inventory and assertions (no behavior change):**
   - enumerate direct-memory mappings and their physical overlap groups;
   - identify which alias views are registered with the GPU;
   - add debug validation that overlapping views agree on backing-byte identity;
   - measure group fan-out and lifetime churn without per-frame unbounded logging.
2. **Backing interval model:**
   - introduce a narrowly scoped direct-memory backing-range/alias query abstraction;
   - define lock ordering and mapping-generation rules;
   - cover split, partial-unmap, fixed-remap, and rollback cases.
3. **Coherence integration:**
   - route CPU mutation publication and GPU ownership transitions through backing
     intervals, while preserving virtual resource callbacks;
   - ensure Buffer, Texture, and BDA consumers see the same mutation generation;
   - handle pre-write readback across all overlapping GPU resource views.
4. **Normal dirty harvesting:**
   - evaluate platform-specific mechanisms (including Linux async UFFD-WP/PAGEMAP_SCAN)
     as producers of backing mutations;
   - preserve the ownership protection path and existing fallback for unsupported systems.
5. **Validation:**
   - add deterministic tests for alias writes, partial overlaps, remap/unmap races,
     GPU-dirty conflicts, hot pages, and dirty-log overflow;
   - compare CPU/GPU bytes and tracker state across all views;
   - benchmark normal-path CPU cost and fallback incidence.

## Explicit non-goals

- Replacing all virtual resource indexing with physical-address indexing.
- Assuming every Guest allocation aliases.
- Propagating state to non-overlapping bytes merely because they share an allocation.
- Treating a lower fault count as proof of correctness.
- Enabling asynchronous dirty harvesting before ownership and alias semantics are covered.

## Current implementation boundary

No runtime code is changed by this design note. The first code change should follow the
inventory and lock/lifetime audit, not precede it. In particular, do not call
`FindMappings` from arbitrary tracker callbacks until the lock order between memory
mapping operations, resource caches, and tracker regions has been established.
