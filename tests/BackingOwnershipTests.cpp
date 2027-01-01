#include "graphics/host_gpu/backingOwnership.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <utility>

namespace {

using Libs::Graphics::BackingOwnership;

void Check(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

void TestHandoffRejectsResolverWithoutRetiringClaim() {
	BackingOwnership ownership;
	const BackingOwnership::Owner previous {BackingOwnership::ResourceKind::Buffer, 31, 2};
	const BackingOwnership::Owner next {BackingOwnership::ResourceKind::Buffer, 32, 2};
	const std::array range {
	    BackingOwnership::ClaimRange {{0x7000, 0x100}, 0xa000}};
	uint64_t previous_claim = 0;
	Check(ownership.Claim(previous, range, 5, previous_claim), "prior claim failed");
	uint64_t next_claim = 0;
	Check(!ownership.ClaimWithHandoff(
	          next, range, 6, next_claim,
	          [](const BackingOwnership::Owner&, uint64_t, uint64_t,
	             std::span<const BackingOwnership::Entry>) { return true; }),
	      "handoff accepted a resolver that did not retire the old claim");
	Check(next_claim == 0, "failed handoff exposed a new claim id");
	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x7000, 0x100}, entries, generation),
	      "query after rejected handoff failed");
	Check(entries.size() == 1 && entries[0].owner.SameResource(previous) &&
	          entries[0].claim_id == previous_claim,
	      "rejected handoff altered the previous owner");
}

void TestHandoffAcrossMoreThanEightOwners() {
	BackingOwnership ownership;
	std::array<BackingOwnership::Owner, 10> previous {};
	std::array<uint64_t, 10> previous_claims {};
	for (uint64_t i = 0; i < previous.size(); ++i) {
		previous[i] = {BackingOwnership::ResourceKind::Buffer, 100 + i, 1};
		const std::array range {
		    BackingOwnership::ClaimRange {{0x4000 + i * 0x100, 0x80}, 0x8000 + i * 0x100}};
		Check(ownership.Claim(previous[i], range, 10 + i, previous_claims[i]),
		      "prior owner claim failed");
	}

	const BackingOwnership::Owner next {BackingOwnership::ResourceKind::Buffer, 999, 1};
	const std::array destination {
	    BackingOwnership::ClaimRange {{0x4000, 0x980}, 0x9000}};
	uint64_t next_claim = 0;
	uint32_t resolved = 0;
	Check(ownership.ClaimWithHandoff(
	          next, destination, 100, next_claim,
	          [&](const BackingOwnership::Owner& owner, uint64_t claim_id, uint64_t tick,
	              std::span<const BackingOwnership::Entry> entries) {
		          Check(entries.size() == 1, "handoff did not receive the complete prior claim");
		          Check(ownership.BeginPublication(owner, claim_id, tick),
		                "prior claim could not enter publication");
		          Check(ownership.CompletePublication(owner, claim_id),
		                "prior claim publication did not retire");
		          ++resolved;
		          return true;
	          }),
	      "handoff failed after resolving more than eight prior owners");
	Check(resolved == previous.size(), "not every prior owner was resolved");
	Check(next_claim != 0, "new owner did not receive a claim id");

	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x4000, 0x980}, entries, generation),
	      "query after multi-owner handoff failed");
	Check(entries.size() == 1 && entries[0].owner.SameResource(next) &&
	          entries[0].claim_id == next_claim,
	      "multi-owner handoff did not leave exactly the new owner");
}

void TestLargeDisjointClaimLookupAndHandoff() {
	BackingOwnership ownership;
	const BackingOwnership::Owner previous {BackingOwnership::ResourceKind::Buffer, 401, 3};
	const BackingOwnership::Owner next {BackingOwnership::ResourceKind::Image, 402, 5};
	std::vector<BackingOwnership::ClaimRange> ranges;
	ranges.reserve(1024);
	for (uint64_t i = 0; i < 1024; ++i) {
		ranges.push_back({{0x100000 + i * 0x100, 0x40}, 0x400000 + i * 0x100});
	}
	uint64_t previous_claim = 0;
	Check(ownership.Claim(previous, ranges, 10, previous_claim),
	      "large disjoint claim failed");

	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x11f000, 0x40}, entries, generation) && entries.size() == 1 &&
	          entries[0].owner.SameResource(previous),
	      "indexed range query did not isolate one fragment");
	Check(ownership.Query({0x11f040, 0x80}, entries, generation) && entries.empty(),
	      "range query returned an adjacent non-overlapping fragment");

	const std::array target {
	    BackingOwnership::ClaimRange {{0x11f000, 0x40}, 0x900000}};
	uint64_t next_claim = 0;
	uint32_t resolver_calls = 0;
	Check(ownership.ClaimWithHandoff(
	          next, target, 20, next_claim,
	          [&](const BackingOwnership::Owner& owner, uint64_t claim_id, uint64_t tick,
	              std::span<const BackingOwnership::Entry> claim_entries) {
		          ++resolver_calls;
		          Check(owner.SameResource(previous) && claim_id == previous_claim,
		                "large handoff selected the wrong previous claim");
		          Check(claim_entries.size() == ranges.size(),
		                "handoff did not collect every disjoint fragment exactly once");
		          Check(ownership.BeginPublication(owner, claim_id, tick),
		                "large previous claim could not enter publication");
		          return ownership.CompletePublication(owner, claim_id);
	          }),
	      "large disjoint handoff failed");
	Check(resolver_calls == 1, "large claim was resolved more than once");
	Check(next_claim != 0, "large handoff did not install the new owner");
}

void TestOverlappingAliasProducerIsRejectedAtomically() {
	BackingOwnership ownership;
	const BackingOwnership::Owner first {BackingOwnership::ResourceKind::Buffer, 51, 4};
	const BackingOwnership::Owner second {BackingOwnership::ResourceKind::Buffer, 52, 7};
	const std::array first_range {
	    BackingOwnership::ClaimRange {{0x50000, 0x100}, 0x100000}};
	const std::array alias_range {
	    BackingOwnership::ClaimRange {{0x50000, 0x100}, 0x200000}};
	uint64_t first_claim = 0;
	uint64_t rejected_claim = 0;
	Check(ownership.Claim(first, first_range, 20, first_claim),
	      "first alias producer claim failed");
	Check(!ownership.Claim(second, alias_range, 21, rejected_claim),
	      "overlapping second alias producer was accepted");
	Check(rejected_claim == 0, "rejected alias producer received a claim id");

	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x50000, 0x100}, entries, generation),
	      "query after rejected alias producer failed");
	Check(entries.size() == 1 && entries[0].owner.SameResource(first) &&
	          entries[0].claim_id == first_claim && entries[0].guest_address == 0x100000,
	      "rejected alias producer changed the existing owner");

	const std::array disjoint_range {
	    BackingOwnership::ClaimRange {{0x50200, 0x80}, 0x200200}};
	uint64_t disjoint_claim = 0;
	Check(ownership.Claim(second, disjoint_range, 22, disjoint_claim),
	      "disjoint producer from the second alias was rejected");
}

void TestDeterministicDisjointClaimModel() {
	BackingOwnership ownership;
	constexpr uint64_t Base = 0x1000000;
	constexpr uint64_t Stride = 0x100;
	constexpr uint64_t Bytes = 0x60;
	constexpr uint32_t Count = 128;
	std::array<uint32_t, Count> order {};
	for (uint32_t i = 0; i < Count; ++i) {
		order[i] = i;
	}
	// Fixed-seed Fisher-Yates: reproducible coverage without a platform RNG dependency.
	uint32_t random = 0x6d2b79f5u;
	for (uint32_t i = Count - 1; i > 0; --i) {
		random = random * 1664525u + 1013904223u;
		const auto j = random % (i + 1);
		std::swap(order[i], order[j]);
	}

	for (uint32_t step = 0; step < Count; ++step) {
		const auto slot = order[step];
		const BackingOwnership::Owner owner {
		    BackingOwnership::ResourceKind::Buffer, 1000u + slot, 1};
		const std::array range {
		    BackingOwnership::ClaimRange {{Base + slot * Stride, Bytes},
		                                  0x4000000 + slot * Stride}};
		uint64_t claim_id = 0;
		Check(ownership.Claim(owner, range, step + 1, claim_id),
		      "disjoint model claim failed");

		std::vector<BackingOwnership::Entry> entries;
		uint64_t generation = 0;
		Check(ownership.Query({Base, Count * Stride}, entries, generation),
		      "disjoint model query failed");
		Check(entries.size() == step + 1, "disjoint model lost or duplicated a live entry");
		for (size_t i = 0; i < entries.size(); ++i) {
			const auto& entry = entries[i];
			Check(entry.range.Valid() && entry.owner.Valid() && entry.claim_id != 0,
			      "disjoint model found invalid ownership metadata");
			Check(entry.guest_address == 0x4000000 + (entry.range.offset - Base),
			      "disjoint model lost backing-to-Guest-VA correspondence");
			if (i != 0) {
				Check(entries[i - 1].range.End() <= entry.range.offset,
				      "disjoint model found overlapping or unordered entries");
			}
		}
	}
}

void TestPublicationRollbackAndResourceGenerationReuse() {
	BackingOwnership ownership;
	const BackingOwnership::Owner old_owner {BackingOwnership::ResourceKind::Buffer, 61, 1};
	const BackingOwnership::Owner reused_owner {BackingOwnership::ResourceKind::Buffer, 61, 2};
	const std::array range {
	    BackingOwnership::ClaimRange {{0x60000, 0x100}, 0x160000}};
	uint64_t old_claim = 0;
	Check(ownership.Claim(old_owner, range, 30, old_claim),
	      "old resource claim failed");
	Check(!ownership.ReleaseResource(old_owner),
	      "resource with live ownership was retired");

	Check(ownership.BeginPublication(old_owner, old_claim, 40),
	      "publication did not begin");
	Check(ownership.AbortPublication(old_owner, old_claim, 30),
	      "failed publication could not restore GPU ownership");
	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x60000, 0x100}, entries, generation) && entries.size() == 1 &&
	          entries[0].state == BackingOwnership::State::GpuOwned &&
	          entries[0].timeline_tick == 30,
	      "publication rollback did not restore the prior owner state");

	Check(ownership.BeginPublication(old_owner, old_claim, 41),
	      "second publication did not begin");
	Check(ownership.CompletePublication(old_owner, old_claim),
	      "completed publication did not retire the old claim");
	Check(ownership.ReleaseResource(old_owner),
	      "resource generation could not retire after publication");
	uint64_t stale_claim = 0;
	Check(!ownership.Claim(old_owner, range, 42, stale_claim) && stale_claim == 0,
	      "retired resource generation accepted a delayed producer");

	uint64_t new_claim = 0;
	Check(ownership.Claim(reused_owner, range, 43, new_claim),
	      "reused slot generation could not claim backing bytes");
	Check(!ownership.CompletePublication(old_owner, old_claim),
	      "stale completion unexpectedly retired a reused slot generation");
	Check(ownership.Query({0x60000, 0x100}, entries, generation) && entries.size() == 1 &&
	          entries[0].owner.SameResource(reused_owner) &&
	          entries[0].claim_id == new_claim,
	      "stale completion changed the reused resource's ownership");
}

void TestOwnershipTransferRejectsUnownedHoles() {
	BackingOwnership ownership;
	const BackingOwnership::Owner source {BackingOwnership::ResourceKind::Image, 81, 2};
	const BackingOwnership::Owner destination {BackingOwnership::ResourceKind::Buffer, 82, 4};
	const std::array source_range {
	    BackingOwnership::ClaimRange {{0x80000, 0x40}, 0x180000}};
	uint64_t source_claim = 0;
	Check(ownership.Claim(source, source_range, 70, source_claim),
	      "partial source claim failed");

	const std::array transfer_across_hole {
	    BackingOwnership::ClaimRange {{0x80000, 0x80}, 0x180000}};
	uint64_t destination_claim = 0;
	Check(!ownership.TransferOwnership(source, destination, transfer_across_hole, 71,
	                                   destination_claim),
	      "ownership transfer manufactured ownership across an unowned hole");
	Check(destination_claim == 0, "rejected transfer exposed a destination claim id");

	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x80000, 0x80}, entries, generation) && entries.size() == 1 &&
	          entries[0].owner.SameResource(source) && entries[0].claim_id == source_claim &&
	          entries[0].range.offset == 0x80000 && entries[0].range.size == 0x40,
	      "rejected transfer changed the source's partial ownership");
}

void TestPartialOwnershipTransferPreservesSourceFragments() {
	BackingOwnership ownership;
	const BackingOwnership::Owner source {BackingOwnership::ResourceKind::Image, 71, 3};
	const BackingOwnership::Owner destination {BackingOwnership::ResourceKind::Image, 72, 5};
	const std::array source_range {
	    BackingOwnership::ClaimRange {{0x70000, 0x100}, 0x170000}};
	uint64_t source_claim = 0;
	Check(ownership.Claim(source, source_range, 50, source_claim),
	      "source image claim failed");

	const std::array transfer {
	    BackingOwnership::ClaimRange {{0x70040, 0x40}, 0x170040}};
	uint64_t destination_claim = 0;
	Check(ownership.TransferOwnership(source, destination, transfer, 60, destination_claim),
	      "partial image ownership transfer failed");

	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x70000, 0x100}, entries, generation) && entries.size() == 3,
	      "partial transfer did not split source and destination ownership");
	Check(entries[0].owner.SameResource(source) && entries[0].range.offset == 0x70000 &&
	          entries[0].range.size == 0x40 && entries[0].guest_address == 0x170000,
	      "leading source fragment was not preserved");
	Check(entries[1].owner.SameResource(destination) && entries[1].range.offset == 0x70040 &&
	          entries[1].range.size == 0x40 && entries[1].guest_address == 0x170040 &&
	          entries[1].claim_id == destination_claim,
	      "transferred fragment has incorrect destination metadata");
	Check(entries[2].owner.SameResource(source) && entries[2].range.offset == 0x70080 &&
	          entries[2].range.size == 0x80 && entries[2].guest_address == 0x170080,
	      "trailing source fragment was not preserved");
}

void TestPartialActivationAndCancellation() {
	BackingOwnership ownership;
	const BackingOwnership::Owner owner {BackingOwnership::ResourceKind::Buffer, 7, 3};
	const std::array ranges {
	    BackingOwnership::ClaimRange {{0x1000, 0x4000}, 0x8000}};
	uint64_t claim_id = 0;
	Check(ownership.Claim(owner, ranges, 11, claim_id, BackingOwnership::State::Reserved),
	      "initial reservation failed");

	const std::array activate {
	    BackingOwnership::Interval {0x2000, 0x1000}};
	Check(ownership.ActivateClaim(owner, claim_id, activate, 19),
	      "partial activation failed");

	std::vector<BackingOwnership::Entry> entries;
	uint64_t generation = 0;
	Check(ownership.Query({0x1000, 0x4000}, entries, generation),
	      "query after activation failed");
	Check(entries.size() == 3, "activation did not split the reservation into three pieces");
	Check(entries[0].range.offset == 0x1000 && entries[0].range.size == 0x1000 &&
	          entries[0].guest_address == 0x8000 &&
	          entries[0].state == BackingOwnership::State::Reserved,
	      "leading reservation lost its Guest VA mapping or state");
	Check(entries[1].range.offset == 0x2000 && entries[1].range.size == 0x1000 &&
	          entries[1].guest_address == 0x9000 &&
	          entries[1].state == BackingOwnership::State::GpuOwned &&
	          entries[1].timeline_tick == 19,
	      "activated interval has incorrect metadata");
	Check(entries[2].range.offset == 0x3000 && entries[2].range.size == 0x2000 &&
	          entries[2].guest_address == 0xa000 &&
	          entries[2].state == BackingOwnership::State::Reserved,
	      "trailing reservation lost its Guest VA mapping or state");

	const auto before_invalid = generation;
	const std::array mixed {
	    BackingOwnership::Interval {0x1000, 0x2000}};
	Check(!ownership.ActivateClaim(owner, claim_id, mixed, 23),
	      "activation accepted a range containing already-active bytes");
	Check(ownership.IsCurrent(before_invalid),
	      "failed activation mutated the registry");

	const std::array cancel_leading {
	    BackingOwnership::Interval {0x1000, 0x1000}};
	Check(ownership.CancelClaim(owner, claim_id, cancel_leading),
	      "partial cancellation of leading reservation failed");
	const std::array cancel_trailing {
	    BackingOwnership::Interval {0x3000, 0x2000}};
	Check(ownership.CancelClaim(owner, claim_id, cancel_trailing),
	      "partial cancellation of trailing reservation failed");

	Check(ownership.Query({0x1000, 0x4000}, entries, generation),
	      "final query failed");
	Check(entries.size() == 1 && entries[0].range.offset == 0x2000 &&
	          entries[0].range.size == 0x1000 &&
	          entries[0].guest_address == 0x9000 &&
	          entries[0].state == BackingOwnership::State::GpuOwned &&
	          entries[0].claim_id == claim_id,
	      "cancellation removed or altered the activated interval");
	Check(!ownership.CancelClaim(owner, claim_id),
	      "whole-claim cancellation removed an active GPU-owned interval");
}


void TestDeterministicFragmentTransitionModel() {
	BackingOwnership ownership;
	constexpr uint64_t Base = 0x200000;
	constexpr uint64_t Guest = 0x820000;
	constexpr uint64_t Unit = 0x10;
	constexpr uint32_t Count = 64;
	const BackingOwnership::Owner owner {BackingOwnership::ResourceKind::Buffer, 901, 7};
	const std::array claim_range {
	    BackingOwnership::ClaimRange {{Base, Count * Unit}, Guest}};
	uint64_t claim_id = 0;
	Check(ownership.Claim(owner, claim_range, 100, claim_id, BackingOwnership::State::Reserved),
	      "fragment model reservation failed");

	std::array<uint32_t, Count> order {};
	std::array<uint8_t, Count> model {}; // 0: reserved, 1: GPU-owned, 2: cancelled.
	for (uint32_t i = 0; i < Count; ++i) {
		order[i] = i;
	}
	uint32_t random = 0x91e10da5u;
	for (uint32_t i = Count - 1; i > 0; --i) {
		random = random * 1664525u + 1013904223u;
		std::swap(order[i], order[random % (i + 1)]);
	}

	for (uint32_t step = 0; step < Count; ++step) {
		const auto unit = order[step];
		const BackingOwnership::Interval part {Base + unit * Unit, Unit};
		if ((unit & 1u) == 0) {
			Check(ownership.ActivateClaim(owner, claim_id,
			                              std::span<const BackingOwnership::Interval>(&part, 1),
			                              200 + step),
			      "fragment model activation failed");
			model[unit] = 1;
		} else {
			Check(ownership.CancelClaim(owner, claim_id,
			                           std::span<const BackingOwnership::Interval>(&part, 1)),
			      "fragment model cancellation failed");
			model[unit] = 2;
		}

		std::vector<BackingOwnership::Entry> entries;
		uint64_t generation = 0;
		Check(ownership.Query({Base, Count * Unit}, entries, generation),
		      "fragment model query failed");
		uint64_t previous_end = Base;
		for (const auto& entry: entries) {
			Check(entry.range.Valid() && entry.range.offset >= previous_end,
			      "fragment model found overlapping or unordered entries");
			Check(entry.owner.SameResource(owner) && entry.claim_id == claim_id,
			      "fragment model changed resource or claim identity");
			Check(entry.guest_address == Guest + (entry.range.offset - Base),
			      "fragment model lost Guest VA correspondence");
			previous_end = entry.range.End();
		}
		for (uint32_t i = 0; i < Count; ++i) {
			const auto address = Base + i * Unit;
			const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& entry) {
				return entry.range.offset <= address && address < entry.range.End();
			});
			if (model[i] == 2) {
				Check(found == entries.end(), "cancelled fragment remained live in the registry");
				continue;
			}
			Check(found != entries.end() && found->range.End() >= address + Unit,
			      "live fragment disappeared or was partially represented");
			Check(found->state == (model[i] == 0 ? BackingOwnership::State::Reserved
			                                     : BackingOwnership::State::GpuOwned),
			      "fragment model observed an incorrect ownership state");
		}

		const auto before_invalid = generation;
		const bool repeated = (unit & 1u) == 0
		                          ? ownership.ActivateClaim(
		                                owner, claim_id,
		                                std::span<const BackingOwnership::Interval>(&part, 1), 999)
		                          : ownership.CancelClaim(
		                                owner, claim_id,
		                                std::span<const BackingOwnership::Interval>(&part, 1));
		Check(!repeated, "fragment model accepted a duplicate transition");
		Check(ownership.IsCurrent(before_invalid),
		      "rejected fragment transition mutated the ownership generation");
	}
}

} // namespace

int main() {
	try {
		TestPartialActivationAndCancellation();
		TestDeterministicFragmentTransitionModel();
		TestOverlappingAliasProducerIsRejectedAtomically();
		TestDeterministicDisjointClaimModel();
		TestPublicationRollbackAndResourceGenerationReuse();
		TestPartialOwnershipTransferPreservesSourceFragments();
		TestOwnershipTransferRejectsUnownedHoles();
		TestLargeDisjointClaimLookupAndHandoff();
		TestHandoffAcrossMoreThanEightOwners();
		TestHandoffRejectsResolverWithoutRetiringClaim();
	} catch (const std::exception& exception) {
		std::cerr << "backing ownership tests failed: " << exception.what() << '\n';
		return 1;
	}
	std::cout << "backing ownership tests passed\n";
	return 0;
}
