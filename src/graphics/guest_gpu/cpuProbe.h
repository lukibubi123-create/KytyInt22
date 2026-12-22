#pragma once

#include "graphics/host_gpu/renderer/drawPrep/prepStats.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace Libs::Graphics::CpuProbe {

// Overlay-gated, thread-local TSC sampling. Per-scope work is accumulated locally and
// published once per 32 scopes, keeping the packet hot path free of per-packet atomics.
enum class Phase : uint32_t { Packet, Op, Fault, WritebackWait, SchedulerWait, Count };
inline constexpr size_t PhaseCount = static_cast<size_t>(Phase::Count);
inline std::atomic<bool> enabled {false};
inline std::array<std::atomic<uint64_t>, PhaseCount> ticks {};

class Scope {
public:
	explicit Scope(Phase phase, bool thread_filter = true) noexcept: m_phase(static_cast<size_t>(phase)) {
		if (thread_filter && enabled.load(std::memory_order_relaxed)) {
			m_start = DrawPrep::PrepStats::Tsc();
		}
	}
	Scope(const Scope&) = delete;
	Scope& operator=(const Scope&) = delete;
	~Scope() {
		if (m_start == 0) return;
		struct Local {
			std::array<uint64_t, PhaseCount> values {};
			uint32_t count = 0;
		};
		static thread_local Local local;
		local.values[m_phase] += DrawPrep::PrepStats::Tsc() - m_start;
		if (++local.count >= 32) {
			for (size_t i = 0; i < PhaseCount; ++i) {
				if (local.values[i] != 0) {
					ticks[i].fetch_add(local.values[i], std::memory_order_relaxed);
				}
			}
			local = {};
		}
	}
private:
	size_t m_phase = 0;
	uint64_t m_start = 0;
};

} // namespace Libs::Graphics::CpuProbe
