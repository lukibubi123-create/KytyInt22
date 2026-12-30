#include "graphics/host_gpu/backingOwnership.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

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

} // namespace

int main() {
	try {
		TestPartialActivationAndCancellation();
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
