#include "graphics/host_gpu/renderer/renderContext.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/hangTrace.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/cleanVerdictCache.h"
#include "graphics/host_gpu/faultCost.h"
#include "graphics/host_gpu/memoryStats.h"
#include "graphics/host_gpu/renderer/drawPrep/cpGaps.h"
#include "graphics/host_gpu/syncEpoch.h"
#include "graphics/host_gpu/vramStats.h"
#include "graphics/presentation/videoOut.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <shared_mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace Libs::Graphics {

namespace {

// KYTY_RENDER_LOCK_ASYMMETRIC (RenderMutex): whether the owner's fast path is used. Requires the
// process-wide store flush.
bool RenderLockAsymmetric() {
#if defined(_WIN32)
	const auto* value = std::getenv("KYTY_RENDER_LOCK_ASYMMETRIC");
	return value != nullptr && std::strcmp(value, "1") == 0;
#else
	return false;
#endif
}

void FlushOtherProcessorsStores() {
#if defined(_WIN32)
	::FlushProcessWriteBuffers();
#endif
}

} // namespace

void RenderMutex::BecomeOwner() {
	EXIT_IF(t_owner);
	m_mutex.Lock(); // no requester inside: a later one finds the owner
	m_owner_exists = true;
	m_asymmetric   = RenderLockAsymmetric();
	m_owner_depth  = 0;
	m_owner_locked = false;
	t_owner        = true;
	m_mutex.Unlock();
}

void RenderMutex::ResignOwner() {
	EXIT_IF(!t_owner || m_owner_depth != 0);
	m_mutex.Lock();
	t_owner        = false;
	m_owner_exists = false;
	m_mutex.Unlock();
}

void RenderMutex::OwnerLockSlow() {
	// A requester holds the mutex or is about to (or the fast path is off): out, then the mutex.
	m_busy.store(0, std::memory_order_release);
	m_mutex.Lock();
	m_owner_locked = true;
}

void RenderMutex::OwnerUnlockSlow() {
	m_owner_locked = false;
	m_mutex.Unlock();
}

void RenderMutex::RequesterLock() {
	if (t_requester_depth++ != 0) {
		return;
	}
	m_mutex.Lock();
	if (!m_owner_exists || !m_asymmetric) {
		return;
	}
	m_requested.store(1, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_seq_cst);
	// The owner's `busy` store is visible now if it made it, and its next acquisition sees the
	// request.
	FlushOtherProcessorsStores();
	while (m_busy.load(std::memory_order_acquire) != 0) {
		std::this_thread::yield();
	}
}

void RenderMutex::RequesterUnlock() {
	if (--t_requester_depth != 0) {
		return;
	}
	m_requested.store(0, std::memory_order_release);
	m_mutex.Unlock();
}

RenderContext::RenderContext(GraphicContext& graphics)
    : m_graphics(graphics), m_render_executor(*this),
      m_command_scheduler(*this, graphics, CommandScheduler::Role::Guest),
      m_descriptor_heap(graphics, m_command_scheduler.GetMasterSemaphore()),
      m_pipeline_cache(graphics), m_sampler_cache(graphics),
      m_buffer_cache(graphics, m_command_scheduler, m_page_manager, m_texture_cache, m_backing_ownership),
      m_texture_cache(graphics, m_command_scheduler, m_page_manager, m_buffer_cache, m_backing_ownership),
      m_occlusion_counter(*this), m_lod_stats(*this) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	EXIT_IF(&m_buffer_cache.GetBackingOwnership() != &m_backing_ownership ||
	        &m_texture_cache.GetBackingOwnership() != &m_backing_ownership);
	// What guest write tracking costs on this PC (faultCost.h), measured before the GPU caches
	// take their first fault.
	FaultCost::SetThreadDescriber([](char* name, uint64_t size) -> int {
		if (GuestGpu::IsGpuThread()) {
			return 0;
		}
		auto self = LibKernel::PthreadSelfOrNull();
		if (self == nullptr) {
			return 2;
		}
		char full[64] {};
		if (name != nullptr && size != 0 && LibKernel::PthreadGetname(self, full) == 0) {
			std::snprintf(name, static_cast<size_t>(size), "%s", full);
		}
		return 1;
	});
	FaultCost::RunStartupBenchmark();
}

RenderContext::~RenderContext() {
	ShutdownGpu();
	m_command_scheduler.Shutdown();
}

void RenderContext::InitializeGpu(VideoOut::VideoOutDriver* video_out) {
	EXIT_IF(m_gpu != nullptr);
	m_video_out = video_out;
	m_gpu       = std::make_unique<GuestGpu>(*this);
	std::unique_lock lock(m_gpu_notify_mutex);
	m_gpu_notify = m_gpu.get();
}

void RenderContext::NotifyGpuProgress() {
	std::shared_lock lock(m_gpu_notify_mutex);
	if (m_gpu_notify != nullptr) {
		m_gpu_notify->NotifyProgress();
	}
}

void RenderContext::ShutdownGpu() {
	if (m_gpu != nullptr && m_buffer_cache.HasPendingBdaStores()) {
		bool drained = false;
		if (GuestGpu::IsGpuThread()) {
			drained = m_buffer_cache.DrainPendingBdaStores();
		} else if (!m_gpu->IsStopping()) {
			m_gpu->WaitForIdle();
			m_gpu->SendCommandSync([&] { drained = m_buffer_cache.DrainPendingBdaStores(); });
		}
		EXIT_IF(!drained);
	}
	{
		std::unique_lock lock(m_gpu_notify_mutex);
		m_gpu_notify = nullptr;
	}
	if (m_gpu != nullptr) {
		m_gpu->Shutdown();
		m_gpu.reset();
	}
	if (m_video_out != nullptr) {
		if (m_command_scheduler.Active()) {
			m_command_scheduler.Finish();
		}
		m_command_scheduler.DrainPriorityOperations();
		m_video_out = nullptr;
	}
}

GuestGpu& RenderContext::GetGpu() const {
	EXIT_IF(m_gpu == nullptr);
	return *m_gpu;
}

VideoOut::VideoOutDriver& RenderContext::GetVideoOut() const {
	EXIT_IF(m_video_out == nullptr);
	return *m_video_out;
}

bool RenderContext::DrainPendingBdaStores() {
	if (GuestGpu::IsGpuThread()) {
		return m_buffer_cache.DrainPendingBdaStores();
	}
	if (!m_buffer_cache.HasPendingBdaStores()) {
		return true;
	}
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		return false;
	}
	bool drained = false;
	m_gpu->SendCommandSync([&] { drained = m_buffer_cache.DrainPendingBdaStores(); });
	return drained;
}

bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {
	// Pending BDA stores precede every Guest access, including reads through aliases that are
	// not GPU-mapped. Drain on the command lane before owner resolution or the VA-local path.
	if (m_buffer_cache.HasPendingBdaStores()) {
		bool drained = false;
		if (GuestGpu::IsGpuThread()) {
			drained = m_buffer_cache.DrainPendingBdaStores();
		} else if (m_gpu != nullptr && !m_gpu->IsStopping()) {
			m_gpu->SendCommandSync([&] { drained = m_buffer_cache.DrainPendingBdaStores(); });
		}
		if (!drained) {
			std::fprintf(stderr,
			             "[guest-fault-reject] reason=pending-bda-drain-failed access=%u va=0x%016llx\n",
			             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr));
			return false;
		}
	}
	// The host reports the faulting byte, not the instruction's access width. Both caches
	// resolve its page; guessing a width can cross the end of a valid guest mapping.
	constexpr uint64_t fault_size = 1;
	if (!IsMapped(fault_vaddr, fault_size)) {
		// A backing alias need not itself be GPU-mapped. Shared-owner tracker watches can still
		// fault there, and must be allowed through so the common backing owner is resolved.
		if (!BackingCoherenceEnabled()) {
			std::fprintf(stderr, "[guest-fault-reject] reason=unmapped-coherence-disabled access=%u va=0x%016llx\n",
			             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr));
			return false;
		}
		for (;;) {
			std::vector<Libs::LibKernel::Memory::GuestBackingInterval> backing;
			uint64_t generation = 0;
			(void)Libs::LibKernel::Memory::QueryGuestBackingIntervals(
			    fault_vaddr, fault_size, &backing, &generation);
			if (generation == 0 || (generation & 1u) != 0) {
				// Mapping writers may wait for the GPU command lane. Only a guest thread can
				// wait for the transaction; the GPU thread must leave the lane runnable.
				if (GuestGpu::IsGpuThread() || m_gpu == nullptr || m_gpu->IsStopping()) {
					std::fprintf(stderr, "[guest-fault-reject] reason=unmapped-unstable-map access=%u va=0x%016llx generation=%llu gpu_thread=%u\n",
					             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr),
					             static_cast<unsigned long long>(generation), GuestGpu::IsGpuThread() ? 1u : 0u);
					return false;
				}
				std::this_thread::yield();
				continue;
			}
			if (backing.empty()) {
				std::fprintf(stderr, "[guest-fault-reject] reason=unmapped-no-backing access=%u va=0x%016llx generation=%llu\n",
				             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr),
				             static_cast<unsigned long long>(generation));
				return false;
			}
			break;
		}
	}
	const MemoryStats::ScopedTimer fault_timer(MemoryStats::Counter::FaultNs);
	const CpGaps::Scope            fault_gap(CpGaps::Cat::Fault);
	// Live cost numbers (faultCost.h); the slow-PC simulation's wait comes first, outside every lock.
	const auto start = FaultCost::NowNs();
	FaultCost::SimulateFault();
	const bool               map = FaultCost::MapEnabled();
	FaultCost::FaultRecord   record;
	MemoryStats::Count(access == PageFaultAccess::Write ? MemoryStats::Counter::WriteFaults
	                                                    : MemoryStats::Counter::ReadFaults);
	bool backing_owner_resolved = false;
	if (BackingCoherenceEnabled()) {
		const bool gpu_thread = GuestGpu::IsGpuThread();
		for (;;) {
			const auto generation = Libs::LibKernel::Memory::GuestBackingMapGeneration();
			if (generation == 0 || (generation & 1u) != 0) {
				// A mapping writer may be waiting for this command lane. Never wait here on
				// the GPU thread; without deferred instruction replay, do not report a
				// VA-local read as a successful resolution of an unstable backing snapshot.
				if (gpu_thread) {
					std::fprintf(stderr, "[guest-fault-reject] reason=unstable-owner-map access=%u va=0x%016llx generation=%llu gpu_thread=1\n",
					             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr),
					             static_cast<unsigned long long>(generation));
					return false;
				}
				if (m_gpu == nullptr || m_gpu->IsStopping()) {
					break;
				}
				std::this_thread::yield();
				continue;
			}
			const auto page = Common::AlignDown(fault_vaddr, TRACKER_PAGE_SIZE);
			bool owner_query_busy = false;
			if (!m_buffer_cache.HasBackingOwner(page, TRACKER_PAGE_SIZE, &owner_query_busy) &&
			    !owner_query_busy) {
				// No central owner overlaps this fault page: avoid the otherwise unconditional
				// synchronous command-lane handoff. The ordinary VA-local fault path still runs.
				break;
			}
			bool busy = false;
			bool resolved = false;
			const auto resolve = [&] {
				return m_buffer_cache.ResolveBackingForRead(page, TRACKER_PAGE_SIZE,
				                                             &backing_owner_resolved, &busy);
			};
			if (gpu_thread) {
				resolved = resolve();
			} else if (m_gpu != nullptr && !m_gpu->IsStopping()) {
				m_gpu->SendCommandSync([&] { resolved = resolve(); });
			} else {
				// Shutdown has stopped the command lane; retain the established fault fallback.
				resolved = true;
			}
			if (resolved && !busy) {
				break;
			}
			if (!busy) {
				std::fprintf(stderr, "[guest-fault-reject] reason=owner-resolve-failed access=%u va=0x%016llx\n",
				             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr));
				return false;
			}
			if (gpu_thread) {
				// Let the fault fail rather than continue with potentially stale VA-local bytes.
				// A future deferred/replay protocol can turn this into a retry without deadlock.
				std::fprintf(stderr, "[guest-fault-reject] reason=owner-resolve-busy access=%u va=0x%016llx\n",
				             static_cast<unsigned>(access), static_cast<unsigned long long>(fault_vaddr));
				return false;
			}
			// The synchronous callback has returned, so the GPU lane is free for the mapping
			// transaction. Retry only from this guest thread after it can observe a stable map.
			std::this_thread::yield();
		}
	}
	if (access == PageFaultAccess::Write) {
		// Both caches' releases of the page reach the host once, when the scope ends and no
		// tracking lock is held (KYTY_DEFER_UNPROTECT).
		const bool nested = PageManager::InDeferUnprotectScope();
		if (map) {
			FaultCost::MapInFault(true);
		}
		uint64_t mark = map ? FaultCost::NowNs() : 0;
		const auto lap = [&](FaultCost::Part part) {
			if (map) {
				const auto now = FaultCost::NowNs();
				record.part_ns[static_cast<int>(part)] += now - mark;
				mark = now;
			}
		};
		{
			const PageManager::DeferUnprotectScope defer_unprotect;
			m_buffer_cache.InvalidateMemory(fault_vaddr, fault_size, true);
			lap(FaultCost::Part::Buffer);
			m_texture_cache.InvalidateMemory(fault_vaddr, fault_size);
			lap(FaultCost::Part::Texture);
			const auto page = Common::AlignDown(fault_vaddr, TRACKER_PAGE_SIZE);
			// A CPU write through one Guest VA mutates every view of the same backing bytes. Make
			// each resource cache observe the mutation before the faulting instruction is retried.
			(void)m_buffer_cache.MarkBackingAliasesCpuModified(page, TRACKER_PAGE_SIZE);
			std::vector<Libs::LibKernel::Memory::GuestBackingAliasRange> aliases;
			uint64_t alias_generation = 0;
			(void)Libs::LibKernel::Memory::QueryGuestBackingAliases(
			    page, TRACKER_PAGE_SIZE, &aliases, &alias_generation);
			if (alias_generation != 0) {
				for (const auto& alias: aliases) {
					if (alias.alias_vaddr != page) {
						m_texture_cache.InvalidateMemory(alias.alias_vaddr, alias.size);
					}
				}
			}
			// The faulting page gets the protection its watchers ask even when neither cache
			// released anything here: another thread may have released it without having applied
			// the release yet. A fault inside an enclosing scope (an emulator write between that
			// scope's releases) applies at once: the enclosing scope ends only after the retry.
			m_page_manager.Reconcile(Common::AlignDown(fault_vaddr, TRACKER_PAGE_SIZE),
			                         TRACKER_PAGE_SIZE, nested);
		}
		lap(FaultCost::Part::Reconcile);
		if (map) {
			FaultCost::MapInFault(false);
		}
		if (nested) {
			Profiler::CountFrameEvent(Profiler::FrameEvent::DeferredUnprotectNestedFaults);
		}
	} else if (backing_owner_resolved) {
		// The central resolver already published the bytes and removed all alias GPU watchers.
		m_page_manager.Reconcile(Common::AlignDown(fault_vaddr, TRACKER_PAGE_SIZE),
		                         TRACKER_PAGE_SIZE, false);
	} else {
		m_buffer_cache.ReadMemory(fault_vaddr, fault_size);
	}
	const auto handler_ns  = FaultCost::NowNs() - start;
	const bool found_dirty = access == PageFaultAccess::Write && MemoryTracker::TakeFaultFoundDirty();
	FaultCost::NoteFault(handler_ns);
	if (map) {
		record.address     = fault_vaddr;
		record.handler_ns  = handler_ns;
		record.write       = access == PageFaultAccess::Write;
		record.found_dirty = found_dirty;
		FaultCost::MapFault(record);
	}
	return true;
}

bool RenderContext::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	// One host update per page for both caches, after their locks (KYTY_DEFER_UNPROTECT).
	const PageManager::DeferUnprotectScope defer_unprotect;
	m_buffer_cache.InvalidateMemory(vaddr, size);
	m_texture_cache.InvalidateMemory(vaddr, size);
	return true;
}

bool RenderContext::PrepareHostOverwrite(uint64_t vaddr, uint64_t size) {
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	const auto watched = m_page_manager.CountWatchedPages(vaddr, size);
	if (watched.write == 0 && watched.access == 0) {
		return false;
	}
	return InvalidateMemory(vaddr, size);
}

bool RenderContext::IsMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Contains(vaddr, size);
}

bool RenderContext::SynchronizeGpuBackingForRead(uint64_t vaddr, uint64_t size) {
	if (!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() ||
	    !m_command_scheduler.Active() || m_command_scheduler.Current().IsInvalid() ||
	    !IsMapped(vaddr, size)) {
		return false;
	}
	// GPU-side consumers must observe older deferred BDA stores too; host page watchers alone
	// cannot serialize a resource upload or backing read that never touches the Guest VA.
	if (m_buffer_cache.HasPendingBdaStores() && !m_buffer_cache.DrainPendingBdaStores()) {
		return false;
	}

	using Libs::LibKernel::Memory::GuestBackingAliasRange;
	// The VA cache indexes are intentionally retained. Resolve the other Guest views first,
	// then ask those existing indexes about each view; never hold the backing-map lock while
	// waiting for GPU work or entering either resource cache.
	static thread_local std::vector<GuestBackingAliasRange> aliases;
	aliases.clear();
	uint64_t map_generation = 0;
	const bool has_backing_aliases =
	    Libs::LibKernel::Memory::QueryGuestBackingAliases(vaddr, size, &aliases, &map_generation);
	if (map_generation == 0) {
		return false;
	}
	// The shared backing registry is the primary owner lookup for resources already on the
	// normal path. Resolve whole producer claims (outside every cache/mapping lock) before the
	// legacy VA-indexed safety checks below; unclaimed accesses still use those checks as fallback.
	if (!m_buffer_cache.ResolveBackingForRead(vaddr, size) ||
	    Libs::LibKernel::Memory::GuestBackingMapGeneration() != map_generation) {
		return false;
	}

	struct View {
		uint64_t address;
		uint64_t size;
		uint64_t backing_offset;
		bool     has_backing;
	};
	std::vector<View> views;
	views.reserve(aliases.size() + 1);
	// Keep the full requested VA too: the backing query intentionally omits holes and
	// non-backing memory, while the existing resource caches are indexed by Guest VA.
	views.push_back({vaddr, size, 0, false});
	if (has_backing_aliases) {
		for (const auto& alias: aliases) {
			if (alias.alias_vaddr == alias.source_vaddr) {
				continue; // already covered by the full source view above
			}
			views.push_back({alias.alias_vaddr, alias.size, alias.backing_offset, true});
		}
	}

	// Exact dirty ranges are removed when a download is queued, before its backing publication.
	// Retired images can likewise have an outstanding publication without a live image owner.
	// Never hold the registry, mapping, texture-cache, or tracker locks over these waits.
	// Side readbacks are published by their faulting guest thread; finish any overlapping one
	// here (already submitted, so this never waits for the current recording).
	for (const auto& view: views) {
		// Cache queries are safe for ranges that are only partly GPU-mapped; they simply
		// report the registered portions. Requiring full IsMapped() coverage here would
		// miss an owner when an alias view crosses a GPU-map boundary.
		m_buffer_cache.CompleteSideReadbacks(view.address, view.size);
		if (const auto tick = m_buffer_cache.PendingBackingPublicationTick(view.address, view.size)) {
			m_command_scheduler.Wait(*tick);
			m_command_scheduler.WaitPriorityOperations(*tick);
		}
	}

	std::vector<GuestRange> view_ranges;
	view_ranges.reserve(views.size());
	bool image_dirty = false;
	for (const auto& view: views) {
		view_ranges.emplace_back(view.address, view.size);
		image_dirty |= m_texture_cache.IsRegionGpuModified(view.address, view.size);
	}

	const bool source_dirty = m_buffer_cache.HasGpuDirtyBytes(vaddr, size);
	std::vector<const View*> dirty_aliases;
	for (const auto& view: views) {
		if (!view.has_backing || !m_buffer_cache.HasGpuDirtyBytes(view.address, view.size)) {
			continue;
		}
		// Two independently dirty VA owners of the same backing bytes have no defined
		// publication order yet. Do not let iteration order choose which GPU copy wins.
		for (const auto* previous: dirty_aliases) {
			const auto previous_end = previous->backing_offset + previous->size;
			const auto current_end  = view.backing_offset + view.size;
			if (previous->backing_offset < current_end &&
			    view.backing_offset < previous_end &&
			    previous->address != view.address) {
				return false;
			}
		}
		dirty_aliases.push_back(&view);
	}
	if (source_dirty && !dirty_aliases.empty()) {
		// The source VA and another alias both claim GPU-dirty bytes. Until ownership is
		// centralized, their relative writer order cannot be inferred safely.
		return false;
	}
	if (image_dirty && (source_dirty || !dirty_aliases.empty())) {
		// Buffer and image copies both claim this backing snapshot. Their relative write
		// order is not represented by the current VA-indexed registries.
		return false;
	}

	if (image_dirty) {
		ImageId    image_id {};
		GuestRange image_range {};
		if (!m_texture_cache.ScheduleUniqueBackingReadback(view_ranges, image_id, image_range)) {
			return false;
		}
		// DownloadImageMemory publishes the whole image. Until the owner registry can expand
		// and validate that complete backing interval, only accept an image wholly covered by
		// one of the already-snapshotted views.
		const bool image_fully_covered = std::any_of(
		    views.begin(), views.end(), [&](const View& view) {
			    return image_range.address >= view.address &&
			           image_range.End() <= view.address + view.size;
		    });
		if (!image_fully_covered) {
			return false;
		}
		const auto tick =
		    m_buffer_cache.PendingBackingPublicationTick(image_range.address, image_range.size);
		if (!tick) {
			return false;
		}
		m_command_scheduler.Wait(*tick);
		m_command_scheduler.WaitPriorityOperations(*tick);
		if (!m_texture_cache.CompleteBackingReadback(image_id, image_range)) {
			return false;
		}
	}

	const auto readback = [this](uint64_t address, uint64_t bytes) {
		HangTrace::SetReadbackKind(HangTrace::ReadbackKind::GpuSync);
		m_buffer_cache.ReadMemory(address, bytes);
		HangTrace::SetReadbackKind(HangTrace::ReadbackKind::Invalidate);
	};
	if (source_dirty) {
		readback(vaddr, size);
	}
	for (const auto* view: dirty_aliases) {
		readback(view->address, view->size);
	}

	// A publication may already have finished since the failed strict read. Every backing view
	// must now be clean, and the same alias snapshot must still describe the mapping.
	for (const auto& view: views) {
		if (m_buffer_cache.HasGpuDirtyBytes(view.address, view.size) ||
		    m_texture_cache.IsRegionGpuModified(view.address, view.size) ||
		    m_buffer_cache.HasPendingBackingPublication(view.address, view.size)) {
			return false;
		}
	}
	return IsMapped(vaddr, size) &&
	       Libs::LibKernel::Memory::GuestBackingMapGeneration() == map_generation;
}

void RenderContext::QueueBackingAliasRefresh() noexcept {
	if (m_gpu == nullptr || m_gpu->IsStopping() ||
	    m_backing_alias_refresh_queued.exchange(true, std::memory_order_acq_rel)) {
		return;
	}
	const bool queued = m_gpu->TrySendCommand([this] {
		m_backing_alias_refresh_queued.store(false, std::memory_order_release);
		const auto generation = Libs::LibKernel::Memory::GuestBackingMapGeneration();
		if (generation == 0 || (generation & 1u) != 0) {
			// The transaction writer never waits for this command. Requeue at the tail so it can
			// finish publishing its even generation before we touch cache/page-watcher state.
			QueueBackingAliasRefresh();
			return;
		}
		const bool buffers_refreshed = m_buffer_cache.RefreshBackingAliases();
		const bool images_refreshed  = m_texture_cache.RefreshBackingAliases();
		if (!buffers_refreshed || !images_refreshed ||
		    Libs::LibKernel::Memory::GuestBackingMapGeneration() != generation) {
			QueueBackingAliasRefresh();
		}
	});
	if (!queued) {
		m_backing_alias_refresh_queued.store(false, std::memory_order_release);
	}
}

void RenderContext::MapMemory(uint64_t vaddr, uint64_t size) {
	std::lock_guard lock(m_mapped_ranges_mutex);
	// GPU mapping changes retire clean-read verdicts (the backing translation has its own
	// generation in the guest address space).
	CleanVerdict::Invalidate(vaddr, size, Coherence::Source::MapMemory);
	m_mapped_ranges.Add(vaddr, size);
	m_buffer_cache.InvalidateBdaSynchronization();
	SyncEpoch::Advance();
}

void RenderContext::UnmapMemory(uint64_t vaddr, uint64_t size) {
	if (CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported memory unmap from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	// The kernel unmaps every free range it is about to (re)map, most of which were never GPU
	// mapped. Buffers, images and GPU-dirty pages only exist inside GPU-mapped ranges, so such an
	// unmap has nothing to invalidate; skip the GPU round trip and full drain it would force.
	if (GuestRange {vaddr, size}.Valid()) {
		std::shared_lock lock(m_mapped_ranges_mutex);
		if (!m_mapped_ranges.Intersects(vaddr, size)) {
			return;
		}
	}
	const auto unmap = [this, vaddr, size] {
		if (m_command_scheduler.Active()) {
			Profiler::ScopedGpuWaitReason wait_reason(Profiler::FrameWait::GpuWaitUnmap);
			const auto                    tick = m_command_scheduler.CurrentTick();
			m_command_scheduler.Finish();
			m_command_scheduler.WaitPriorityOperations(tick);
		}
		// Mapping teardown is the final opportunity to resolve claims while their Guest VA
		// correspondence is still valid. Each overlapping claim is published as a whole.
		if (GuestGpu::IsGpuThread()) {
			EXIT_IF(!m_buffer_cache.ResolveBackingForRead(vaddr, size));
		}
		m_buffer_cache.InvalidateMemory(vaddr, size);
		m_texture_cache.UnmapMemory(vaddr, size);
		std::lock_guard lock(m_mapped_ranges_mutex);
		CleanVerdict::Invalidate(vaddr, size, Coherence::Source::UnmapMemory);
		m_mapped_ranges.Subtract(vaddr, size);
		m_buffer_cache.InvalidateBdaSynchronization();
		SyncEpoch::Advance();
	};
	// Shutdown still owns the GPU while queued rendering drains, but its command lane no
	// longer accepts external work. Use the guest GPU's state for the teardown route.
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		unmap();
		return;
	}
	m_gpu->SendCommandSync(unmap);
}

void RenderContext::PrepareBda() {
	if (!m_bda_logged) {
		Log::WriteToConsoleAndLog("GPU: using buffer device address (BDA) shader memory access.\n");
		m_bda_logged = true;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	m_buffer_cache.SynchronizeBdaBuffers(m_mapped_ranges);
	m_fault_process_pending = true;
}

void RenderContext::NoteHostBackingWrite(uint64_t vaddr, uint64_t size,
                                         HostWriter writer) noexcept {
	const auto states = m_buffer_cache.CountPageStates(vaddr, size);
	Profiler::CountFrameEvent(Profiler::FrameEvent::HostBackingWrites);
	if (states.gpu_dirty == 0 && states.clean == 0) {
		return;
	}
	Profiler::CountFrameEvent(Profiler::FrameEvent::HostBackingWriteGpuDirtyPages, states.gpu_dirty);
	Profiler::CountFrameEvent(Profiler::FrameEvent::HostBackingWriteCleanPages, states.clean);
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
		std::fprintf(stderr,
		             "HostBackingWrite: %s addr=0x%016" PRIx64 " size=0x%" PRIx64
		             " lands on %" PRIu64 " GPU-dirty and %" PRIu64
		             " clean tracked page(s) the tracker is not told about\n",
		             writer == HostWriter::LodStats ? "LOD-statistics report" : "occlusion result",
		             vaddr, size, states.gpu_dirty, states.clean);
	}
}

// KYTY_HOST_WRITE_TRACKING=0 leaves emulator writes of guest bytes untold to the tracker again
// (only NoteHostBackingWrite counts them). Same spellings as the other renderer switches.
static bool HostWriteTrackingEnabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_HOST_WRITE_TRACKING");
		if (value == nullptr || value[0] == '\0') {
			return true;
		}
		return !(std::strcmp(value, "0") == 0 || std::strcmp(value, "false") == 0 ||
		         std::strcmp(value, "off") == 0);
	}();
	return enabled;
}

void RenderContext::PrepareHostBackingWrite(uint64_t vaddr, uint64_t size,
                                            HostWriter writer) noexcept {
	if (m_buffer_cache.HasPendingBdaStores()) {
		if (GuestGpu::IsGpuThread()) {
			if (!m_buffer_cache.IsDrainingPendingBdaStores()) {
				EXIT_IF(!m_buffer_cache.DrainPendingBdaStores());
			}
		} else {
			EXIT("HostBackingWrite: cannot bypass pending BDA store ordering from a foreign thread\n");
		}
	}
	// Only the GPU thread: it alone marks pages GPU-dirty, so the ownership checked below cannot
	// change before the invalidation (which would then download from a completion runner).
	if (!HostWriteTrackingEnabled() || !GuestGpu::IsGpuThread() || !IsMapped(vaddr, size)) {
		NoteHostBackingWrite(vaddr, size, writer);
		return;
	}
	const auto states = m_buffer_cache.CountPageStates(vaddr, size);
	if (states.gpu_dirty == 0 && states.clean != 0 &&
	    !m_texture_cache.IsRegionGpuModified(vaddr, size)) {
		// Clean tracked pages and no GPU-owned bytes: the transition a guest write fault makes
		// (CPU-dirty and writable, fills forgotten, images over them invalidated), before the
		// bytes land. The next GPU use of the range then uploads them, as after a guest write.
		Profiler::CountFrameEvent(Profiler::FrameEvent::HostBackingWrites);
		Profiler::CountFrameEvent(Profiler::FrameEvent::HostBackingWriteCleanPages, states.clean);
		Profiler::CountFrameEvent(Profiler::FrameEvent::HostBackingWritesTracked);
		(void)InvalidateMemory(vaddr, size);
		return;
	}
	// GPU-owned bytes (a guest write would first download them, which a write made in a
	// completion cannot), or nothing tracked as clean: counted and reported as before.
	NoteHostBackingWrite(vaddr, size, writer);
}

void RenderContext::NoteGuestProtection(uint64_t vaddr, uint64_t size, bool allows_read,
                                        bool allows_write) noexcept {
	Profiler::CountFrameEvent(Profiler::FrameEvent::GuestProtectCalls);
	{
		std::shared_lock lock(m_mapped_ranges_mutex);
		if (!m_mapped_ranges.Intersects(vaddr, size)) {
			return;
		}
	}
	const auto watched = m_page_manager.CountWatchedPages(vaddr, size);
	// Pages whose tracking protection the new guest mode replaces: a write-watched page that
	// becomes writable, an access-watched page that becomes readable or writable.
	const auto overridden = (allows_write ? watched.write : 0u) +
	                        (allows_read || allows_write ? watched.access : 0u);
	const bool restricts = !allows_read || !allows_write;
	Profiler::CountFrameEvent(Profiler::FrameEvent::GuestProtectWatchedPages,
	                          watched.write + watched.access);
	Profiler::CountFrameEvent(Profiler::FrameEvent::GuestProtectOverriddenPages, overridden);
	if (restricts) {
		Profiler::CountFrameEvent(Profiler::FrameEvent::GuestProtectRestrictsGpuMemory);
	}
	if (overridden == 0 && !restricts) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
		std::fprintf(stderr,
		             "GuestProtect: addr=0x%016" PRIx64 " size=0x%" PRIx64
		             " read=%d write=%d on GPU memory: %" PRIu64 " write-watched and %" PRIu64
		             " access-watched page(s), %" PRIu64 " whose tracking protection it replaces\n",
		             vaddr, size, allows_read ? 1 : 0, allows_write ? 1 : 0, watched.write,
		             watched.access, overridden);
	}
}

void RenderContext::RunGarbageCollector() {
	const CpGaps::Scope gap(CpGaps::Cat::Gc);
	if (m_fault_process_pending) {
		m_fault_process_pending = false;
		m_buffer_cache.ProcessFaultBuffer();
	}
	m_texture_cache.ProcessDownloadImages();
	m_texture_cache.RunGarbageCollector();
	m_buffer_cache.RunGarbageCollector();
	m_graphics.TrimRetiredImages();
	if (VramStats::ReportDue()) {
		ReportVram();
	}
}

void RenderContext::ReportVram() {
	using VramStats::ToMiB;
	const auto now   = std::time(nullptr);
	std::tm    local {};
#if defined(_WIN32)
	localtime_s(&local, &now);
#else
	localtime_r(&now, &local);
#endif
	char clock[16];
	std::strftime(clock, sizeof(clock), "%H:%M:%S", &local);
	VramStats::Line("==== %s +%.1f s", clock, VramStats::Seconds());
	m_graphics.ReportVramStats();
	{
		std::shared_lock lock(m_mapped_ranges_mutex);
		uint64_t         mapped = 0;
		uint64_t         lowest = UINT64_MAX;
		uint64_t         highest = 0;
		m_mapped_ranges.ForEach([&](uint64_t begin, uint64_t end) {
			mapped += end - begin;
			lowest  = std::min(lowest, begin);
			highest = std::max(highest, end);
		});
		VramStats::Line("guest GPU mappings: %.1f MiB in %zu ranges, 0x%" PRIx64 "..0x%" PRIx64, ToMiB(mapped),
		                m_mapped_ranges.Size(), lowest == UINT64_MAX ? 0 : lowest, highest);
	}
	m_texture_cache.ReportVram();
	m_buffer_cache.ReportVram();
	m_pipeline_cache.ReportRamStats();
	VramStats::Flush();
}

void RenderContext::AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it != m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.push_back({eq, event_id});
}

void RenderContext::DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it == m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.erase(it);
}

void RenderContext::TriggerInterrupt(int event_id, uint32_t context_id) {
	std::vector<InterruptEqRegistration> registrations;
	{
		Common::LockGuard lock(m_interrupt_mutex);
		for (const auto& registration: m_interrupt_eqs) {
			if (registration.event_id == event_id) {
				registrations.push_back(registration);
			}
		}
	}

	for (const auto& registration: registrations) {
		const auto result = LibKernel::EventQueue::KernelTriggerEvent(
		    registration.eq, static_cast<uintptr_t>(registration.event_id),
		    LibKernel::EventQueue::KERNEL_EVFILT_GRAPHICS,
		    reinterpret_cast<void*>(static_cast<uintptr_t>(context_id)));
		if (result == LibKernel::KERNEL_ERROR_EBADF || result == LibKernel::KERNEL_ERROR_ENOENT) {
			DeleteInterruptEq(registration.eq, registration.event_id);
			continue;
		}
		EXIT_NOT_IMPLEMENTED(result != OK);
	}
}

} // namespace Libs::Graphics
