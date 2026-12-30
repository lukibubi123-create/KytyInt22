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
	} catch (const std::exception& exception) {
		std::cerr << "backing ownership tests failed: " << exception.what() << '\\n';
		return 1;
	}
	std::cout << "backing ownership tests passed\\n";
	return 0;
}
