# Guest backing and alias mapping inventory

Status: source audit on `research/memory-residency`; no runtime behavior changed.

## Finding: there are two mapping registries, not one

The direct-memory allocator's `PhysicalMemory::m_mappings` in
`src/kernel/memory.cpp` records guest virtual views of allocated physical ranges.
`PhysicalMemory::FindMappings(phys_addr, len)` can enumerate and clip those views.
This is useful for direct-memory allocation/release bookkeeping, but it is not the
complete identity of the bytes visible through the process guest address space.

The actual shared guest backing is managed by `GuestBackingStore` in
`src/kernel/memoryAddressSpace.inc`. Its `m_maps` records
`{vaddr, size, backing_offset, mode}`; `MapFixed` inserts entries and
`UnmapOne` removes or replaces ranges. Direct-memory views use this shared backing
so remapping the same backing offset creates real aliases. Flexible-memory mappings
also use backing offsets and are represented by this address-space registry.
Consequently, a future alias-coherence index must be derived from backing offsets in
`GuestBackingStore`, not only from `PhysicalMemory::m_mappings`.

## Existing lookup and lifetime behavior

- `GuestBackingStore::BackingAlias(vaddr, size)` resolves only when one mapping
  contains the entire requested range. It returns a pointer into the process-lifetime
  backing view; it does not enumerate other guest VAs that map the same offsets.
- `BackingAliasCached` and the per-thread mapping cache accelerate reads. Their
  generation tags are invalidated on mapping changes. They are read-translation
  caches, not a suitable reverse-alias registry.
- `m_maps` is protected by a `std::shared_mutex`. Reads use `MapReadLock`;
  writes invalidate mapping hints and update the map under exclusive locking.
- Unmap is not a single critical section: `Unmap` snapshots target segments while
  locked, performs one or more OS unmaps/remaps, and `UnmapOne` changes the registry
  in separate locked sections. Windows partial unmap can rebuild surviving views;
  rollback can remap removed segments. Any alias snapshot must account for these
  intermediate states and only be published after the mapping transaction commits.
- `MapFixed` has platform-specific ordering. Windows performs the OS view mapping
  before publishing the entry; Linux holds the map lock while replacing the view and
  updating `m_maps`. This asymmetry must be preserved or deliberately normalized.
- The backing view itself remains mapped for the store lifetime, so stale backing
  pointers do not point to freed host memory. That does not make stale guest-VA to
  backing-offset translations correct after a remap.

## GPU state is still virtual-address indexed

`RenderContext::MapMemory/UnmapMemory` maintain GPU-mapped virtual ranges.
BufferCache, TextureCache, PageManager and MemoryTracker track guest virtual ranges.
`MemoryTracker::MarkRegionAsCpuModified`, GPU ownership marks, and readback-pending
state currently mutate the addressed virtual range; they do not enumerate backing
aliases. `RenderContext::PrepareHostOverwrite` and `HandleFault` likewise enter
through a virtual address.

This confirms the required bridge: retain VA resource identity, but use backing
interval identity to discover the other VA views whose GPU-visible state must be
coherently updated.

## Locking and transaction constraints

1. Do not call renderer/cache/tracker callbacks while holding
   `GuestBackingStore::m_mutex`. Those paths can submit or wait for GPU work and
   acquire tracker/cache locks.
2. Do not call `PhysicalMemory::FindMappings` from tracker callbacks as a shortcut:
   it is a separate, incomplete registry and would add a second lock-order edge.
3. Do not expose a reverse-alias result as a long-lived raw snapshot without a map
   generation or transaction token. Unmap/remap can invalidate it between lookup and
   use.
4. An alias query must define behavior for ranges spanning multiple backing entries,
   partial overlap, duplicate mappings, and holes. The current single-view
   `BackingAlias` contract does not cover these cases.
5. A committed mapping transaction should publish one coherent mapping-generation
   change covering all affected VA and backing intervals. Rollback must not leave
   the reverse index describing a state that the OS views or `m_maps` do not have.

## Recommended first implementation boundary

Add a read-only backing-interval query to `GuestBackingStore` that, under its map
lock, translates a guest range into clipped backing intervals and can enumerate
overlapping guest views. Keep it internal to the address-space layer initially.
Test exact alias, partial overlap, disjoint ranges, split mappings, holes, partial
unmap, remap to a different offset, and failed-unmap rollback. Do not yet call GPU
cache/tracker code from this query.

Only after the query and mapping transaction semantics are tested should a separate
GPU-thread integration layer consume snapshots and fan out coherence transitions.
The integration must perform GPU readback/synchronization outside mapping and tracker
locks, then revalidate the mapping generation before publishing state. This keeps
the normal path complete without introducing lock inversion or stale-alias updates.


## Initial read-only alias query

The first runtime primitive is now present:

- `QueryGuestBackingAliases(vaddr, size, ranges, generation)` translates each mapped
  source segment into backing offsets, enumerates every overlapping Guest view, and
  clips each result to the exact shared interval. It includes the source view itself,
  skips holes in the source range, and returns deterministic backing/source/alias order.
- The query reads `GuestBackingStore::m_maps` under a shared mapping lock. It does
  not call the renderer, caches, or tracker while holding that lock.
- `GuestBackingMapGeneration()` exposes an even/odd transaction generation, separate
  from the optional per-region generation used to keep read-translation cache entries
  valid under `KYTY_MAP_REGION_EPOCH`. Even values identify committed map states;
  odd values indicate an in-flight mapping transaction.
- The current implementation scans the mapping table for each source segment
  (`O(source segments × mapped views)`). This is deliberately a correctness-first
  discovery primitive, not yet a hot-path index. Before frequent normal-path use,
  measure mapping counts and add an interval index only if the measured fanout/cost
  warrants it.
- The generation identifies a mapping-table snapshot; it is not yet a transaction
  token for concurrent OS view replacement. Do not use it to authorize GPU coherence
  fan-out until map/unmap publication ordering is made transactional across both the
  OS views and `m_maps`.

A focused test now covers clipped partial overlap, unrelated backing intervals,
source holes, remapping to an overlapping backing offset, split adjacent source
mappings, and generation changes. The test is registered in both the full
`VirtualMemoryAllocationTests` suite and its backing-transfer subset. It has not yet
been built or run in this environment.


## Mapping transaction publication

The public alias-query wrapper now acquires `g_memory_operation_mutex` before
entering the backing store. This mutex is already held across the complete Guest
map/unmap ABI operations and batch operations, including platform view replacement,
partial-unmap reconstruction, and rollback. The recursive form also permits safe
queries from code already executing inside a memory operation on the same thread.

Consequently, a query cannot observe the intermediate states produced while
`Unmap` removes and reconstructs split mappings. The backing-store shared lock
still protects `m_maps` itself; the outer operation lock supplies transaction
atomicity across the OS view and the registry. The returned generation therefore
identifies a committed mapping-operation boundary, rather than an intermediate
registry mutation. This relies on all Guest backing map/unmap mutations continuing
to flow through the serialized memory-operation layer; new internal mutation paths
must preserve that rule or introduce an equivalent transaction guard.

Lock order for this API is:

1. `g_memory_operation_mutex`
2. `GuestBackingStore::m_mutex` (shared for the snapshot)

No renderer, cache, or tracker callback runs while either lock is held. A future
GPU coherence consumer must copy the snapshot, release both locks, perform any
required GPU synchronization, then reacquire/revalidate before publishing state.

## Mapping transaction publication

The alias query uses a non-blocking transaction seqlock rather than acquiring
`g_memory_operation_mutex`. That global mutex protects ABI mapping transactions,
but a query can run on the GPU thread while a guest unmap holds it and waits for
the GPU thread to drain. Blocking the GPU thread on that mutex would create a
lock/wait cycle.

`GuestBackingStore::MapFixed` and the outer `Unmap` operation now use a recursive
writer transaction guard. The outermost writer publishes an odd generation before
any OS view replacement and an even generation after all registry changes or
rollback have completed. Nested remaps during partial-unmap reconstruction remain
inside the same odd/even interval. Writers are serialized by a dedicated recursive
mutex; readers do not acquire it.

`QueryAliases` reads the generation before and after taking the mapping-table
shared lock and after collecting the result. It returns no snapshot if a transaction
was already active or began during the query. A caller must treat this as a retry /
fallback condition, never as an empty alias set. The query therefore cannot block a
GPU thread on a mapping operation that may be waiting for that same GPU thread.
A zero output generation on failure means the snapshot was invalidated/in progress
(or the input was invalid); a false result with a nonzero even generation means
the source range contains no mapped backing bytes.

The even generation identifies a committed mapping-operation boundary. This
covers Guest backing map/unmap mutations routed through `MapFixed` and `Unmap`;
new mutation paths must use the same transaction guard. The query still invokes no
renderer, cache, or tracker callback while holding the backing-table lock.
