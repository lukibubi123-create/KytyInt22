# Resource placement and residency architecture

## Status

Initial source inventory and architectural target for `research/memory-residency`.
This document is a design/implementation baseline; it does not change runtime
allocation behavior.

The purpose of this work is broader than reducing Guest write faults. Kyty needs
a central resource and memory manager that makes placement decisions when a
resource is created, tracks the backing and all Guest virtual views, and coordinates
CPU/GPU ownership and residency throughout the resource lifetime.

## Architectural principle

Guest virtual addresses remain valid resource identities and access paths. They do
not, by themselves, determine where the corresponding host GPU resource must live.

Keep these identities distinct:

1. **Guest virtual view**: the address range visible to emulated CPU/GPU code.
2. **Guest backing**: the shared bytes and backing offsets behind one or more Guest
   virtual views.
3. **Host resource**: the Vulkan buffer/image (or other representation) used by
   the renderer.
4. **Host allocation and placement**: the Vulkan memory type/heap chosen for that
   resource, including device-local, host-visible, and host-cached properties.
5. **Residency/lifetime**: whether the resource is resident, sparse, cached, retired,
   or eligible for eviction.

These are related by explicit metadata, not collapsed into one address or one
memory type. A Guest allocation marked GPU-oriented is not automatically a
Vulkan device-local allocation, and a host-visible Vulkan allocation is not
automatically a coherent Guest alias.

## Existing placement mechanisms found in source

### Vulkan allocator and images

- `GraphicContext::CreateImage` in `src/graphics/host_gpu/vma.cpp` normally
  requires `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`.
- Image allocation uses VMA's within-budget flag when driver budget reporting is
  available and system-memory fallback is enabled.
- On allocation pressure Kyty releases retained images, asks the texture cache to
  evict unused images, retries, and finally relaxes the device-local requirement.
  The fallback can place optimal images in system/host memory. A further retry
  drops the device-local preference entirely.
- Sparse image mip allocations follow a similar device-local-first policy and
  can fall back to any compatible memory type.
- `KYTY_IMAGE_SYSMEM_FALLBACK=0` disables the system-memory fallback. The default
  currently permits it.

### Vulkan buffers

- `MemoryUsage` in `renderer/cache/streamBuffer.h` currently has
  `DeviceLocal`, `Upload`, `Download`, and `Stream`; there is no explicit
  general-purpose `Shared` placement class.
- `streamBuffer.cpp` maps DeviceLocal and Stream to
  `VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE`, and Upload/Download to
  `VMA_MEMORY_USAGE_AUTO_PREFER_HOST`. Upload/Stream request sequential host
  access; Download requests random host access.
- Optional host-cached and device-local host-visible upload/readback modes refine
  those choices. The latter are BAR/ReBAR-style paths, gated by memory properties
  and explicit options; they are not equivalent to a general shared Guest backing.
- Guest buffers created by BufferCache use DeviceLocal intent. If allocation fails,
  the current code releases retained allocations, asks the texture cache for memory
  relief, retries, and eventually permits over-budget allocation or host/system
  memory fallback.
- The BDA shared-block allocator option controls VMA suballocation/dedicated
  allocation, not whether the data is CPU/GPU shared. BDA address calculation
  already accounts for a nonzero allocation offset.
- Utility buffers already distinguish upload, download, stream, and device-local
  roles. These distinctions should be preserved and formalized rather than replaced
  with one generic shared pool.

### Placement observability

- Buffer allocations already query their actual VMA memory properties and classify
  their live bytes as device-local or non-device-local in `VramStats`.
- Image allocations can fall back to non-device-local memory, but the previous
  statistics path counted every image as device-local. The current branch now queries
  `vmaGetAllocationMemoryProperties` on image creation and destruction and accounts
  the allocation using the actual selected memory type. This is diagnostic-only; it
  does not alter placement or fallback behavior.
- The existing report still aggregates the resource totals into device-local versus
  non-device-local buckets. The current implementation now additionally tracks live
  ordinary VMA-backed images and buffers by their actual Vulkan memory type, broken
  down by resource kind. The report can therefore distinguish, for example, Guest
  buffers placed in a host-visible device-local type from images placed in a separate
  device-local type. Sparse allocations remain in the aggregate image totals but are
  not yet attributed to a memory type individually.

### Residency and pressure

- TextureCache supports optional sparse mip residency when device support is present.
- BufferCache has an optional sparse BDA page-table path.
- VMA and the caches already report device memory usage, query driver budgets, retain
  reusable native images, and evict cache entries under pressure.
- These are useful building blocks, but placement intent, fallback decisions,
  residency, and backing coherence are currently spread across allocator, Buffer,
  Image, and cache code.

### Guest memory and aliases

- GuestBackingStore owns Guest virtual-to-backing mappings and the alias query
  introduced on this branch.
- `KernelAllocateDirectMemory` stores the Guest ABI's `memory_type` in
  `PhysicalMemory::AllocatedBlock`; mapping operations carry it into the direct
  mapping and `VirtualRanges` metadata. This value is currently Guest-side
  metadata, not a Vulkan memory-type index and not a host heap placement decision.
  Its semantics must be decoded from the emulated platform ABI before it can inform
  host placement.
- Direct Guest backing aliasing is independent of Vulkan allocation placement.
  A Vulkan resource can be a device-local representation of Guest bytes, while
  Guest virtual aliases still refer to one shared backing allocation.
- The backing alias query is therefore a coherence relation, not a placement
  policy and not a substitute for resource ownership.

## Target resource classes

The following are logical placement intents. They must be resolved against actual
Vulkan memory types/heaps and device capabilities; they are not hard-coded physical
memory promises.

| Intent | Preferred placement | Typical use | Expected CPU/GPU traffic |
|---|---|---|---|
| GPU-local | Device-local | sampled/storage images, render targets, GPU working buffers | GPU-heavy; explicit upload/readback |
| CPU upload | Host-visible, sequential-write optimized | staging and upload rings | CPU writes, GPU reads |
| CPU readback | Host-visible, random-read optimized; cached preferred | readback staging | GPU writes, CPU reads |
| Shared access | Host-visible and GPU-visible, coherent where available; device-local BAR may be preferred on discrete GPUs | genuinely CPU/GPU concurrently accessed resources, BDA/interop cases where semantics require it | CPU and GPU both access the same allocation |
| Sparse/resident | Device-local pages allocated for resident portions | streamed texture mips and sparse tables | residency changes independently of logical resource identity |

**Shared is an access/ownership contract, not simply another name for host-visible.**
On a discrete GPU, host-visible memory may be a small BAR aperture or ordinary
system memory with very different bandwidth. On a unified-memory GPU, device-local
and host-visible may be the same heap. Placement must use memory-type properties,
heap budget, and access pattern rather than assuming either topology.

A resource may have more than one host representation. For example, a CPU upload
source can remain in Guest RAM while the sampled image is device-local. That is
not a failed shared allocation; it is a deliberate GPU-local representation with
an explicit transfer and dirty/ownership protocol.

## Placement decision inputs

The central policy must receive enough information at resource creation to make
a stable, explainable decision:

- resource kind and usage (sampled, storage, render/depth target, BDA, transfer,
  upload/readback, CPU-visible);
- access direction and expected frequency (CPU-write/GPU-read, GPU-write/CPU-read,
  concurrent/random access);
- Guest mapping/backing semantics and whether multiple virtual views share bytes;
- resource size, alignment, sparse/residency granularity, and lifetime/streaming hints;
- Vulkan memory-type compatibility, heap topology, current budget/usage, and device
  capabilities (including host-visible device-local memory);
- whether a safe alternate representation exists and the cost of maintaining it.

The result should record the selected intent, actual memory type/heap properties,
fallback reason, and residency policy. Allocation failure must be an explicit
placement transition with telemetry, not an invisible relaxation of flags.

## Correctness invariants

1. Placement is selected before normal use, not in a page-fault handler.
2. CPU/GPU ownership and dirty state are tracked independently of the chosen heap.
3. All Guest virtual aliases of the same backing bytes observe one coherent mutation
   and ownership history.
4. A CPU overwrite cannot pass an outstanding GPU owner without the owner's data
   being published first.
5. A GPU write cannot silently supersede another owner of overlapping backing bytes.
6. Eviction or residency loss cannot discard the only current copy of resource data.
7. Allocation fallback preserves correctness and is measurable; it must not become
   the preferred path simply because it avoids a more complete placement design.
8. Fault handling remains a last-resort recovery path for unsupported or missed cases.

## Implementation plan

### 1. Complete placement inventory

- Trace every host Buffer and Image creation site to its usage flags, VMA policy,
  lifetime, cache ownership, and Guest backing relationship.
- Trace Guest memory-type and direct-memory allocation semantics separately from
  Vulkan host heap selection.
- Record actual selected Vulkan memory types/heaps and allocation fallback reasons
  in bounded diagnostics/statistics.
- Identify resources whose current device-local-first policy is intentional versus
  those that are CPU-visible or genuinely shared by design.

### 2. Introduce explicit placement intent and policy

- Add a small typed placement description at the host resource boundary; do not
  add a new enum value until its allocation and synchronization contract is defined.
- Centralize memory-type selection/fallback policy so Buffer and Image allocation
  cannot drift into different undocumented rules.
- Keep existing upload/download/stream specializations and sparse allocation
  behavior working.
- Expose selected placement and fallback reason to resource diagnostics.

### 3. Connect placement to backing and ownership

- Associate host representations with Guest backing intervals while retaining Guest
  VA resource identity.
- Establish one owner (or explicitly ordered, non-conflicting owners) per backing
  interval before enabling alias-wide CPU/GPU coherence.
- Perform synchronization outside mapping/cache/tracker locks, then revalidate
  mapping and owner generations before committing state.

### 4. Make residency first-class

- Connect cache lifetime and sparse mip residency to the resource manager.
- Budget by actual heap and allocation class, not a single undifferentiated VRAM
  counter.
- Make eviction preserve the newest copy and report why a resource was evicted or
  moved to a fallback placement.

### 5. Replace routine fault dependence

- Route supported CPU mutations and GPU ownership transitions through the central
  resource/backing model.
- Use platform dirty-harvesting mechanisms only as mutation producers; retain a
  separate guard for writes that must wait for GPU readback.
- Keep faults as a repair/fallback path and measure their reason/category.

## Performance constraints

- No per-access linear scan of every resource or every mapping.
- Build indexes by backing interval and resource identity; choose interval-tree,
  sorted-vector, or sharded structures only after measuring actual counts and
  mutation rates.
- Keep placement decisions on creation/recreation paths, not draw hot paths.
- Batch heap budget queries and telemetry; do not query Vulkan memory properties
  or budgets for each resource access.
- Keep synchronization callbacks outside global mapping/cache locks.
- Add caches only with generation-based invalidation and measurable hit/miss data.
- Leave room for parallel dirty harvesting and batched readback, but do not add
  multithreading before ownership and ordering are correct.

## First implementation boundary

The next runtime change should not immediately move every resource to Shared or
change all allocation flags. First add the placement metadata/policy at the
allocation boundary and instrument actual outcomes while preserving current
behavior. This gives us a verifiable baseline and lets subsequent policy changes
be made per resource class without destabilizing the existing renderer.


## Current branch boundary (2027-01-01)

The alias-coherence and ownership work has progressed beyond the initial inventory
described above. The branch now has a Guest backing alias query, generation-checked
mapping transactions, a shared backing-byte ownership registry, CPU-side handoff,
buffer/image producer integration, BDA alias canonicalization and settle logic, and
independent color/depth/stencil ownership paths. These mechanisms preserve Guest VA
resource identity while connecting overlapping views through backing offsets; they
do not select Vulkan heap placement.

The central placement policy proposed in this document is still **not implemented**:
Vulkan Buffer/Image allocation continues to use the existing allocator policies and
fallbacks described in the source inventory. There is no claim that resources are
centrally classified by access pattern, that actual heap choice is recorded as a
placement intent, or that residency/eviction is coordinated by a unified resource
manager. The backing ownership registry is a coherence mechanism, not that manager.

For current backing-coherence implementation details and validation blockers, see
[alias-coherence.md](alias-coherence.md) and
[backing-coherence-exit-checklist.md](backing-coherence-exit-checklist.md).
The next resource-placement work should therefore begin with typed placement
metadata and bounded allocation telemetry while preserving current allocation
behavior; changing memory flags before that inventory exists would conflate
placement policy with the separate ownership problem.
