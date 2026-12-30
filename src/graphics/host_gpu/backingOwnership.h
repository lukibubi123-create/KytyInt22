#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_BACKINGOWNERSHIP_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_BACKINGOWNERSHIP_H_

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace Libs::Graphics {

// The common ownership index for Guest backing bytes. Guest VAs remain resource identities;
// this table answers which host resource currently owns a particular backing interval.
class BackingOwnership {
public:
	enum class ResourceKind : uint8_t { Buffer, Image };
	enum class State : uint8_t { Reserved, GpuOwned, Publishing };

	struct Interval {
		uint64_t offset = 0;
		uint64_t size   = 0;

		[[nodiscard]] bool Valid() const noexcept {
			return size != 0 && offset <= std::numeric_limits<uint64_t>::max() - size;
		}
		[[nodiscard]] uint64_t End() const noexcept { return offset + size; }
	};

	// Maps the first backing byte of this claim range to the Guest VA from which this
	// resource's bytes can be read back. This is per interval: one resource may cover
	// disjoint backing allocations whose Guest VAs have no common offset relationship.
	struct ClaimRange {
		Interval range;
		uint64_t guest_address = 0;

		[[nodiscard]] bool Valid() const noexcept {
			return range.Valid() &&
			       guest_address <= std::numeric_limits<uint64_t>::max() - range.size;
		}
	};

	struct Owner {
		ResourceKind kind               = ResourceKind::Buffer;
		uint64_t     resource_id         = 0;
		uint64_t     resource_generation = 0;

		// SlotVector identities are (index, generation), not just an index. Keep this
		// conversion here so producer hooks cannot accidentally omit the reuse generation.
		template <typename Slot>
		[[nodiscard]] static Owner FromSlot(ResourceKind kind, const Slot& id) noexcept {
			return {kind, id.index, id.generation};
		}

		[[nodiscard]] bool Valid() const noexcept {
			return resource_id != std::numeric_limits<uint32_t>::max() &&
			       resource_generation != 0;
		}

		[[nodiscard]] bool SameResource(const Owner& other) const noexcept {
			return Valid() && other.Valid() && kind == other.kind &&
			       resource_id == other.resource_id &&
			       resource_generation == other.resource_generation;
		}
	};

	struct Entry {
		Interval range;
		Owner    owner;
		// Guest VA corresponding to range.offset. Clipping/splitting adjusts this value.
		uint64_t guest_address = 0;
		uint64_t claim_id      = 0;
		uint64_t timeline_tick = 0;
		State    state         = State::GpuOwned;
	};

	// Claim is an all-or-nothing ownership transition. A different live owner on any
	// overlapping byte rejects the entire claim; callers must publish/resolve it first.
	// Re-claiming bytes for the same resource creates a new claim id, so an old completion
	// cannot retire a newer GPU write. A false return must prevent the caller from committing
	// the GPU write: otherwise the registry would retain a false single-owner view.
	[[nodiscard]] bool Claim(const Owner& owner, std::span<const ClaimRange> ranges,
	                         uint64_t timeline_tick, uint64_t& claim_id,
	                         State initial_state = State::GpuOwned) {
		claim_id = 0;
		if (!owner.Valid()) {
			return false;
		}
		std::vector<ClaimRange> normalized;
		if (!Normalize(ranges, normalized)) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		if (IsRetiredLocked(owner)) {
			return false;
		}
		// SortAndMerge keeps live entries disjoint and ordered by backing offset. Probe
		// only the entries intersecting each normalized range instead of rescanning the registry.
		for (const auto& range: normalized) {
			auto current = std::upper_bound(
			    m_entries.begin(), m_entries.end(), range.range.offset,
			    [](uint64_t offset, const Entry& entry) { return offset < entry.range.End(); });
			for (; current != m_entries.end() && current->range.offset < range.range.End(); ++current) {
				if (!current->owner.SameResource(owner) || current->state != State::GpuOwned) {
					// Even the same resource cannot start a newer overlapping write while an
					// older publication is in flight: its worker could otherwise publish stale bytes.
					return false;
				}
			}
		}
		if (m_next_claim_id == 0 || m_next_claim_id == std::numeric_limits<uint64_t>::max()) {
			return false;
		}
		const auto next_claim = m_next_claim_id++;

		// Retain the same resource's portions outside the new write claim. Guest VA advances
		// with the backing offset, so every retained fragment remains independently readable.
		std::vector<Entry> retained;
		retained.reserve(m_entries.size() + normalized.size() * 2);
		for (const auto& current: m_entries) {
			if (!current.owner.SameResource(owner)) {
				retained.push_back(current);
				continue;
			}
			uint64_t cursor = current.range.offset;
			auto range = std::upper_bound(
			    normalized.begin(), normalized.end(), cursor,
			    [](uint64_t offset, const ClaimRange& candidate) {
				    return offset < candidate.range.End();
			    });
			for (; range != normalized.end() && range->range.offset < current.range.End(); ++range) {
				const auto cut_begin = std::max(cursor, range->range.offset);
				const auto cut_end = std::min(current.range.End(), range->range.End());
				if (cursor < cut_begin) {
					retained.push_back(Slice(current, cursor, cut_begin));
				}
				cursor = std::max(cursor, cut_end);
				if (cursor == current.range.End()) {
					break;
				}
			}
			if (cursor < current.range.End()) {
				retained.push_back(Slice(current, cursor, current.range.End()));
			}
		}
		for (const auto& range: normalized) {
			retained.push_back({range.range, owner, range.guest_address, next_claim,
			                    timeline_tick, initial_state});
		}
		m_entries = std::move(retained);
		SortAndMerge();
		claim_id = next_claim;
		++m_generation;
		return true;
	}

	// Resolve every conflicting owner before transferring these bytes. Resolver is called
	// with no registry lock held and receives the complete claim (not merely the intersecting
	// fragment), because a publication may cover several disjoint backing intervals. It must
	// finish publication and retire that exact claim. Any concurrent registry mutation invalidates
	// the snapshot and restarts the handoff. A failed resolver or exhausted retry budget rejects
	// the new write; callers must not record the GPU command after false.
	template <typename Resolver>
	[[nodiscard]] bool ClaimWithHandoff(const Owner& owner, std::span<const ClaimRange> ranges,
	                                    uint64_t timeline_tick, uint64_t& claim_id,
	                                    Resolver&& resolver, uint32_t max_retries = 8,
	                                    State initial_state = State::GpuOwned) {
		claim_id = 0;
		if (!owner.Valid()) {
			return false;
		}
		std::vector<ClaimRange> normalized;
		if (!Normalize(ranges, normalized)) {
			return false;
		}
		// Successful conflict resolutions are forward progress, not failed retries.
		// Count only snapshots invalidated without retiring the conflict we asked the
		// resolver to publish; otherwise a perfectly valid handoff with > max_retries
		// independent owners would fail after resolving the first few owners.
		uint32_t retries = 0;
		for (;;) {
			struct ClaimKey {
				Owner owner;
				uint64_t claim_id = 0;
			};
			const auto key_less = [](const ClaimKey& a, const ClaimKey& b) {
				if (a.owner.kind != b.owner.kind) return a.owner.kind < b.owner.kind;
				if (a.owner.resource_id != b.owner.resource_id) {
					return a.owner.resource_id < b.owner.resource_id;
				}
				if (a.owner.resource_generation != b.owner.resource_generation) {
					return a.owner.resource_generation < b.owner.resource_generation;
				}
				return a.claim_id < b.claim_id;
			};
			const auto same_key = [](const ClaimKey& a, const ClaimKey& b) {
				return a.owner.SameResource(b.owner) && a.claim_id == b.claim_id;
			};
			std::vector<ClaimKey> conflict_keys;
			std::vector<Entry> conflicts;
			uint64_t snapshot_generation = 0;
			{
				std::scoped_lock lock {m_mutex};
				if (IsRetiredLocked(owner)) {
					return false;
				}
				snapshot_generation = m_generation;
				for (const auto& range: normalized) {
					auto current = std::upper_bound(
					    m_entries.begin(), m_entries.end(), range.range.offset,
					    [](uint64_t offset, const Entry& entry) {
						    return offset < entry.range.End();
					    });
					for (; current != m_entries.end() &&
					       current->range.offset < range.range.End(); ++current) {
						if (current->owner.SameResource(owner)) {
							continue;
						}
					conflict_keys.push_back({current->owner, current->claim_id});
					}
				}
				std::sort(conflict_keys.begin(), conflict_keys.end(), key_less);
				conflict_keys.erase(
				    std::unique(conflict_keys.begin(), conflict_keys.end(), same_key),
				    conflict_keys.end());
				// Pull each conflicting claim's complete fragment set in one registry pass.
				// Sorting by key also makes resolver grouping deterministic even when fragments
				// of one claim are separated by unrelated backing intervals.
				for (const auto& entry: m_entries) {
					const ClaimKey key {entry.owner, entry.claim_id};
					if (std::binary_search(conflict_keys.begin(), conflict_keys.end(), key, key_less)) {
						conflicts.push_back(entry);
					}
				}
				std::sort(conflicts.begin(), conflicts.end(), [&](const Entry& a, const Entry& b) {
					const ClaimKey ka {a.owner, a.claim_id};
					const ClaimKey kb {b.owner, b.claim_id};
					if (key_less(ka, kb)) return true;
					if (key_less(kb, ka)) return false;
					return a.range.offset < b.range.offset;
				});
			}
			if (conflicts.empty()) {
				if (!IsCurrent(snapshot_generation)) {
					if (++retries >= max_retries) {
						return false;
					}
					continue;
				}
				return Claim(owner, normalized, timeline_tick, claim_id, initial_state);
			}
			// A claim may have been split into multiple fragments. Invoke the resolver once
			// per (resource generation, claim id), passing all its fragments together.
			bool snapshot_changed = false;
			for (std::size_t first = 0; first < conflicts.size();) {
				std::size_t last = first + 1;
				while (last < conflicts.size() &&
				       conflicts[last].owner.SameResource(conflicts[first].owner) &&
				       conflicts[last].claim_id == conflicts[first].claim_id) {
					++last;
				}
				const auto& conflict_owner = conflicts[first].owner;
				const auto  conflict_id    = conflicts[first].claim_id;
				if (!resolver(conflict_owner, conflict_id, conflicts[first].timeline_tick,
				              std::span<const Entry>(conflicts.data() + first, last - first))) {
					return false;
				}
				// A resolver returning true must have retired this exact claim. A generation
				// change caused only by unrelated activity is not sufficient progress.
				{
					std::scoped_lock lock {m_mutex};
					if (std::any_of(m_entries.begin(), m_entries.end(), [&](const Entry& entry) {
						    return entry.owner.SameResource(conflict_owner) &&
						           entry.claim_id == conflict_id;
					    })) {
						return false;
					}
				}
				first = last;
				// The snapshot is now stale. Restart against current owners; successful
				// retirement above is progress and does not consume the contention budget.
				if (!IsCurrent(snapshot_generation)) {
					snapshot_changed = true;
					break;
				}
			}
			if (snapshot_changed) {
				continue;
			}
			// No conflict was retired and the snapshot stayed stable: avoid spinning
			// forever if a resolver reports success without changing the registry.
			return false;
		}
	}

	// Atomically transfers exact bytes from one already-materialized GPU resource to another.
	// The caller records the GPU copy first, then invokes this before allowing later GPU/CPU work
	// to observe the new owner. Unlike CompletePublication, this does not claim Guest backing was
	// updated: the destination resource becomes authoritative for the transferred intervals.
	[[nodiscard]] bool TransferOwnership(const Owner& source, const Owner& destination,
	                                     std::span<const ClaimRange> ranges, uint64_t timeline_tick,
	                                     uint64_t& claim_id) {
		claim_id = 0;
		if (!source.Valid() || !destination.Valid() || source.SameResource(destination)) {
			return false;
		}
		std::vector<ClaimRange> normalized;
		if (!Normalize(ranges, normalized)) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		if (IsRetiredLocked(destination) || m_next_claim_id == 0 ||
		    m_next_claim_id == std::numeric_limits<uint64_t>::max()) {
			return false;
		}
		for (const auto& range: normalized) {
			auto current = std::upper_bound(
			    m_entries.begin(), m_entries.end(), range.range.offset,
			    [](uint64_t offset, const Entry& entry) {
				    return offset < entry.range.End();
			    });
			uint64_t cursor = range.range.offset;
			for (; current != m_entries.end() && current->range.offset < range.range.End(); ++current) {
				if (current->range.End() <= cursor) {
					continue;
				}
				// A transfer must move bytes that the source (or an already materialized
				// destination fragment) actually owns. Do not manufacture destination ownership
				// across a hole just because the requested range spans it.
				if (current->range.offset > cursor ||
				    (!current->owner.SameResource(source) &&
				     !current->owner.SameResource(destination)) ||
				    current->state != State::GpuOwned) {
					return false;
				}
				const auto expected_guest = range.guest_address + (cursor - range.range.offset);
				const auto current_guest = current->guest_address + (cursor - current->range.offset);
				if (expected_guest != current_guest) {
					return false;
				}
				cursor = std::min(current->range.End(), range.range.End());
				if (cursor == range.range.End()) {
					break;
				}
			}
			if (cursor != range.range.End()) {
				return false;
			}
		}
		const auto next_claim = m_next_claim_id++;
		std::vector<Entry> updated;
		updated.reserve(m_entries.size() + normalized.size() * 2);
		for (const auto& current: m_entries) {
			if (!current.owner.SameResource(source) && !current.owner.SameResource(destination)) {
				updated.push_back(current);
				continue;
			}
			uint64_t cursor = current.range.offset;
			auto range = std::upper_bound(
			    normalized.begin(), normalized.end(), cursor,
			    [](uint64_t offset, const ClaimRange& candidate) {
				    return offset < candidate.range.End();
			    });
			for (; range != normalized.end() && range->range.offset < current.range.End(); ++range) {
				const auto begin = std::max(cursor, range->range.offset);
				const auto end = std::min(current.range.End(), range->range.End());
				if (cursor < begin) {
					updated.push_back(Slice(current, cursor, begin));
				}
				cursor = std::max(cursor, end);
				if (cursor == current.range.End()) {
					break;
				}
			}
			if (cursor < current.range.End()) {
				updated.push_back(Slice(current, cursor, current.range.End()));
			}
		}
		for (const auto& range: normalized) {
			updated.push_back({range.range, destination, range.guest_address, next_claim,
			                   timeline_tick, State::GpuOwned});
		}
		m_entries = std::move(updated);
		SortAndMerge();
		claim_id = next_claim;
		++m_generation;
		return true;
	}

	// Activates a producer reservation after its destination buffer/tracker state has been
	// prepared. CPU faults encountering Reserved claims must not treat them as published data.
	[[nodiscard]] bool ActivateClaim(const Owner& owner, uint64_t claim_id, uint64_t timeline_tick) {
		if (!owner.Valid() || claim_id == 0) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		bool found = false;
		for (const auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				if (entry.state != State::Reserved) {
					return false;
				}
				found = true;
			}
		}
		if (!found) {
			return false;
		}
		for (auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				entry.state = State::GpuOwned;
				entry.timeline_tick = timeline_tick;
			}
		}
		++m_generation;
		return true;
	}

	// Activates only the selected backing intervals of a producer reservation. The
	// operation is atomic: every requested byte must still belong to this exact Reserved
	// claim, and unselected fragments retain their original claim id and Guest VA mapping.
	[[nodiscard]] bool ActivateClaim(const Owner& owner, uint64_t claim_id,
	                                 std::span<const Interval> ranges, uint64_t timeline_tick) {
		return TransformPublication(owner, claim_id, ranges, State::Reserved,
		                            State::GpuOwned, timeline_tick, false);
	}

	// Marks the complete claim as in-flight publication. The owner remains authoritative
	// until the publication completes; readers can wait for timeline_tick without guessing a VA.
	[[nodiscard]] bool BeginPublication(const Owner& owner, uint64_t claim_id,
	                                    uint64_t timeline_tick) {
		std::scoped_lock lock {m_mutex};
		bool found = false;
		for (const auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				if (entry.state != State::GpuOwned) {
					return false;
				}
				found = true;
			}
		}
		if (!found) {
			return false;
		}
		for (auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				entry.state         = State::Publishing;
				entry.timeline_tick = timeline_tick;
			}
		}
		++m_generation;
		return true;
	}

	// Starts publication for only the backing intervals actually being read back. A claim may
	// cover several disjoint Guest views and a buffer readback may publish only one subset; the
	// remaining bytes must stay GPU-owned. The operation is all-or-nothing and rejects ranges
	// which are not completely covered by this exact live claim.
	[[nodiscard]] bool BeginPublication(const Owner& owner, uint64_t claim_id,
	                                    std::span<const Interval> ranges,
	                                    uint64_t timeline_tick) {
		return TransformPublication(owner, claim_id, ranges, State::GpuOwned,
		                            State::Publishing, timeline_tick, false);
	}

	// Removes only the exact claim that was published. A newer write by the same resource
	// has a different claim id and cannot be accidentally cleared by this completion.
	[[nodiscard]] bool CompletePublication(const Owner& owner, uint64_t claim_id) {
		std::scoped_lock lock {m_mutex};
		bool found = false;
		for (const auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				if (entry.state != State::Publishing) {
					return false;
				}
				found = true;
			}
		}
		if (!found) {
			return false;
		}
		std::erase_if(m_entries, [&](const Entry& entry) {
			return entry.owner.SameResource(owner) && entry.claim_id == claim_id;
		});
		++m_generation;
		return true;
	}

	// Rolls back a failed readback attempt without releasing ownership. The original owner
	// remains GPU-authoritative and a later handoff can retry after the underlying cause is fixed.
	[[nodiscard]] bool AbortPublication(const Owner& owner, uint64_t claim_id,
	                                    uint64_t previous_tick) {
		if (!owner.Valid() || claim_id == 0) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		bool found = false;
		for (const auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				if (entry.state != State::Publishing) {
					return false;
				}
				found = true;
			}
		}
		if (!found) {
			return false;
		}
		for (auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				entry.state = State::GpuOwned;
				entry.timeline_tick = previous_tick;
			}
		}
		++m_generation;
		return true;
	}

	// Completes only the published subset. Unpublished fragments retain their original claim
	// id, Guest VA correspondence and GPU ownership, so a later readback can retire them.
	[[nodiscard]] bool CompletePublication(const Owner& owner, uint64_t claim_id,
	                                       std::span<const Interval> ranges) {
		return TransformPublication(owner, claim_id, ranges, State::Publishing,
		                            State::GpuOwned, 0, true);
	}

	// Cancels a producer reservation which has not been submitted. Publishing claims cannot
	// be cancelled: their publication must finish or the resource must remain owned.
	[[nodiscard]] bool CancelClaim(const Owner& owner, uint64_t claim_id) {
		if (!owner.Valid() || claim_id == 0) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		bool found = false;
		for (const auto& entry: m_entries) {
			if (entry.owner.SameResource(owner) && entry.claim_id == claim_id) {
				if (entry.state != State::Reserved) {
					return false;
				}
				found = true;
			}
		}
		if (!found) {
			return false;
		}
		std::erase_if(m_entries, [&](const Entry& entry) {
			return entry.owner.SameResource(owner) && entry.claim_id == claim_id;
		});
		++m_generation;
		return true;
	}

	// Cancels only selected intervals of an unsubmitted reservation. Remaining Reserved
	// fragments keep their exact claim identity and Guest VA correspondence.
	[[nodiscard]] bool CancelClaim(const Owner& owner, uint64_t claim_id,
	                               std::span<const Interval> ranges) {
		return TransformPublication(owner, claim_id, ranges, State::Reserved,
		                            State::Reserved, 0, true);
	}

	// Permanently retires this exact slot generation. Retirement is atomic with Claim:
	// once this returns true, no delayed producer can attach a new claim to a freed slot.
	// A reused SlotVector index has a different generation and is a distinct Owner.
	[[nodiscard]] bool ReleaseResource(const Owner& owner) {
		if (!owner.Valid()) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		if (std::any_of(m_entries.begin(), m_entries.end(), [&](const Entry& entry) {
			    return entry.owner.SameResource(owner);
		    })) {
			return false;
		}
		auto& retired_generation = m_retired_generation[{owner.kind, owner.resource_id}];
		if (retired_generation < owner.resource_generation) {
			retired_generation = owner.resource_generation;
			++m_generation;
		}
		return true;
	}

	[[nodiscard]] bool HasEntries() const {
		std::scoped_lock lock {m_mutex};
		return !m_entries.empty();
	}

	// Snapshot every live fragment owned by one exact resource generation. The result is
	// metadata only; callers resolve claims after this method releases the registry lock.
	[[nodiscard]] bool QueryOwner(const Owner& owner, std::vector<Entry>& result,
	                              uint64_t& generation) const {
		result.clear();
		generation = 0;
		if (!owner.Valid()) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		for (const auto& entry: m_entries) {
			if (entry.owner.SameResource(owner)) {
				result.push_back(entry);
			}
		}
		generation = m_generation;
		return true;
	}

	// Returns clipped owner intervals for one backing query. The caller must release this
	// snapshot's lock scope before waiting or calling BufferCache/TextureCache, then validate
	// the generation before committing a state transition.
	[[nodiscard]] bool Query(Interval range, std::vector<Entry>& result,
	                         uint64_t& generation) const {
		result.clear();
		generation = 0;
		if (!range.Valid()) {
			return false;
		}
		std::scoped_lock lock {m_mutex};
		// Entries are globally disjoint and sorted, so a point/range lookup is logarithmic
		// plus the number of fragments actually returned.
		auto entry = std::upper_bound(
		    m_entries.begin(), m_entries.end(), range.offset,
		    [](uint64_t offset, const Entry& candidate) {
			    return offset < candidate.range.End();
		    });
		for (; entry != m_entries.end() && entry->range.offset < range.End(); ++entry) {
			auto clipped = *entry;
			const auto begin = std::max(entry->range.offset, range.offset);
			const auto end   = std::min(entry->range.End(), range.End());
			clipped.guest_address += begin - entry->range.offset;
			clipped.range = {begin, end - begin};
			result.push_back(clipped);
		}
		generation = m_generation;
		return true;
	}

	[[nodiscard]] bool IsCurrent(uint64_t generation) const noexcept {
		std::scoped_lock lock {m_mutex};
		return generation != 0 && generation == m_generation;
	}

	[[nodiscard]] uint64_t Generation() const noexcept {
		std::scoped_lock lock {m_mutex};
		return m_generation;
	}

private:
	[[nodiscard]] bool IsRetiredLocked(const Owner& owner) const noexcept {
		const auto it = m_retired_generation.find({owner.kind, owner.resource_id});
		return it != m_retired_generation.end() &&
		       owner.resource_generation <= it->second;
	}

	// Atomically transitions/removes a selected subset of one claim. Every requested byte must
	// be covered by entries in the expected state before any entry is changed.
	[[nodiscard]] bool TransformPublication(const Owner& owner, uint64_t claim_id,
	                                       std::span<const Interval> ranges, State expected,
	                                       State replacement, uint64_t timeline_tick, bool erase) {
		if (!owner.Valid() || claim_id == 0 || ranges.empty()) {
			return false;
		}
		std::vector<Interval> normalized;
		normalized.reserve(ranges.size());
		for (const auto& range: ranges) {
			if (!range.Valid()) {
				return false;
			}
			normalized.push_back(range);
		}
		std::sort(normalized.begin(), normalized.end(), [](const auto& a, const auto& b) {
			return a.offset < b.offset;
		});
		std::size_t out = 0;
		for (const auto& range: normalized) {
			if (out != 0 && range.offset <= normalized[out - 1].End()) {
				const auto end = std::max(normalized[out - 1].End(), range.End());
				normalized[out - 1].size = end - normalized[out - 1].offset;
			} else {
				normalized[out++] = range;
			}
		}
		normalized.resize(out);

		std::scoped_lock lock {m_mutex};
		for (const auto& range: normalized) {
			uint64_t cursor = range.offset;
			auto entry = std::upper_bound(
			    m_entries.begin(), m_entries.end(), cursor,
			    [](uint64_t offset, const Entry& candidate) {
				    return offset < candidate.range.End();
			    });
			while (cursor < range.End()) {
				if (entry == m_entries.end() || entry->range.offset > cursor ||
				    !entry->owner.SameResource(owner) || entry->claim_id != claim_id ||
				    entry->state != expected) {
					return false;
				}
				cursor = std::min(range.End(), entry->range.End());
				++entry;
			}
		}

		std::vector<Entry> updated;
		updated.reserve(m_entries.size() + normalized.size() * 2);
		for (const auto& entry: m_entries) {
			if (!entry.owner.SameResource(owner) || entry.claim_id != claim_id) {
				updated.push_back(entry);
				continue;
			}
			uint64_t cursor = entry.range.offset;
			auto range = std::upper_bound(
			    normalized.begin(), normalized.end(), cursor,
			    [](uint64_t offset, const Interval& candidate) {
				    return offset < candidate.End();
			    });
			for (; range != normalized.end() && range->offset < entry.range.End(); ++range) {
				const auto begin = std::max(cursor, range->offset);
				const auto end = std::min(entry.range.End(), range->End());
				if (cursor < begin) {
					updated.push_back(Slice(entry, cursor, begin));
				}
				if (!erase && begin < end) {
					auto selected = Slice(entry, begin, end);
					selected.state = replacement;
					selected.timeline_tick = timeline_tick;
					updated.push_back(selected);
				}
				cursor = std::max(cursor, end);
				if (cursor == entry.range.End()) {
					break;
				}
			}
			if (cursor < entry.range.End()) {
				updated.push_back(Slice(entry, cursor, entry.range.End()));
			}
		}
		m_entries = std::move(updated);
		SortAndMerge();
		++m_generation;
		return true;
	}

	[[nodiscard]] static bool Overlaps(Interval a, Interval b) noexcept {
		return a.offset < b.End() && b.offset < a.End();
	}

	[[nodiscard]] static Entry Slice(const Entry& entry, uint64_t begin, uint64_t end) {
		auto result = entry;
		result.guest_address += begin - entry.range.offset;
		result.range = {begin, end - begin};
		return result;
	}

	[[nodiscard]] static bool Normalize(std::span<const ClaimRange> ranges,
	                                    std::vector<ClaimRange>& normalized) {
		normalized.clear();
		if (ranges.empty()) {
			return false;
		}
		for (const auto& range: ranges) {
			if (!range.Valid()) {
				return false;
			}
			normalized.push_back(range);
		}
		std::sort(normalized.begin(), normalized.end(), [](const auto& a, const auto& b) {
			return a.range.offset < b.range.offset;
		});
		std::size_t out = 0;
		for (const auto& range: normalized) {
			if (out != 0 && range.range.offset < normalized[out - 1].range.End()) {
				// Overlapping backing bytes with different Guest VA correspondence cannot be
				// represented as one unambiguous readback owner. Reject rather than guess.
				const auto& previous = normalized[out - 1];
				const auto expected_guest = previous.guest_address +
				                            (range.range.offset - previous.range.offset);
				if (range.guest_address != expected_guest) {
					return false;
				}
				const auto end = std::max(previous.range.End(), range.range.End());
				normalized[out - 1].range.size = end - previous.range.offset;
			} else if (out != 0 && range.range.offset == normalized[out - 1].range.End() &&
			           range.guest_address == normalized[out - 1].guest_address +
			                                     normalized[out - 1].range.size) {
				normalized[out - 1].range.size += range.range.size;
			} else {
				normalized[out++] = range;
			}
		}
		normalized.resize(out);
		return true;
	}

	void SortAndMerge() {
		std::sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) {
			if (a.range.offset != b.range.offset) {
				return a.range.offset < b.range.offset;
			}
			return a.range.End() < b.range.End();
		});
		std::vector<Entry> merged;
		merged.reserve(m_entries.size());
		for (const auto& entry: m_entries) {
			if (!merged.empty()) {
				auto& previous = merged.back();
				if (previous.range.End() == entry.range.offset &&
				    previous.guest_address + previous.range.size == entry.guest_address &&
				    previous.owner.SameResource(entry.owner) &&
				    previous.claim_id == entry.claim_id && previous.state == entry.state &&
				    previous.timeline_tick == entry.timeline_tick) {
					previous.range.size += entry.range.size;
					continue;
				}
			}
			merged.push_back(entry);
		}
		m_entries = std::move(merged);
	}

	mutable std::mutex m_mutex;
	// Correctness-first prototype: mutations and snapshots are O(number of owned intervals).
	// Replace the scan with an interval index only after measuring real owner counts and churn;
	// this registry is not intended to be queried from per-instruction or page-fault hot paths.
	std::vector<Entry> m_entries;
	// Highest retired generation per (resource kind, slot index). This keeps tombstones
	// bounded by the number of cache slots rather than by total lifetime allocations.
	std::map<std::pair<ResourceKind, uint64_t>, uint64_t> m_retired_generation;
	uint64_t          m_generation    = 1;
	uint64_t          m_next_claim_id = 1;
};

} // namespace Libs::Graphics

#endif
