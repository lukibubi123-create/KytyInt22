#ifndef KYTY_COMMON_MATSTATS_H_
#define KYTY_COMMON_MATSTATS_H_

// KYTY_MAT_STATS=1: once per second, print resource materializations per presented frame and
// their wall time per call (waits included), split by shaders with indirect images.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Common::MatStats {

inline std::atomic<uint64_t> g_calls {0}, g_ns {0}, g_indirect_calls {0}, g_indirect_ns {0};

inline bool Enabled() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_MAT_STATS");
		return v != nullptr && std::strcmp(v, "1") == 0;
	}();
	return on;
}

inline uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

inline void Add(uint64_t ns, bool indirect) {
	g_calls.fetch_add(1, std::memory_order_relaxed);
	g_ns.fetch_add(ns, std::memory_order_relaxed);
	if (indirect) {
		g_indirect_calls.fetch_add(1, std::memory_order_relaxed);
		g_indirect_ns.fetch_add(ns, std::memory_order_relaxed);
	}
}

// Called by the presenting thread only.
inline void Present() {
	if (!Enabled()) return;
	static uint64_t frames = 0;
	static uint64_t start  = NowNs();
	++frames;
	const uint64_t now = NowNs();
	if (now - start < 1000000000ull) return;
	const auto calls  = g_calls.exchange(0, std::memory_order_relaxed);
	const auto ns     = g_ns.exchange(0, std::memory_order_relaxed);
	const auto icalls = g_indirect_calls.exchange(0, std::memory_order_relaxed);
	const auto ins    = g_indirect_ns.exchange(0, std::memory_order_relaxed);
	const double f    = static_cast<double>(frames);
	std::printf("MatStats: fps=%.1f calls/frame=%.0f us/call=%.2f ms/frame=%.2f "
	            "indirect_calls/frame=%.0f indirect_us/call=%.2f\n",
	            f * 1e9 / static_cast<double>(now - start), static_cast<double>(calls) / f,
	            calls != 0 ? static_cast<double>(ns) / 1e3 / static_cast<double>(calls) : 0.0,
	            static_cast<double>(ns) / 1e6 / f, static_cast<double>(icalls) / f,
	            icalls != 0 ? static_cast<double>(ins) / 1e3 / static_cast<double>(icalls) : 0.0);
	std::fflush(stdout);
	frames = 0;
	start  = now;
}

} // namespace Common::MatStats

#endif
