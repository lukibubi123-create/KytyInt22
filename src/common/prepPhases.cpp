#include "common/prepPhases.h"

#include <array>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

namespace Common::PrepPhases {

namespace Detail {
uint64_t ThreadCpuTimeNs() noexcept {
#ifdef _WIN32
	FILETIME creation {}, exit {}, kernel {}, user {};
	if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
	ULARGE_INTEGER k {}, u {};
	k.LowPart = kernel.dwLowDateTime;
	k.HighPart = kernel.dwHighDateTime;
	u.LowPart = user.dwLowDateTime;
	u.HighPart = user.dwHighDateTime;
	return (k.QuadPart + u.QuadPart) * 100u;
#else
	timespec value {};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0) return 0;
	return static_cast<uint64_t>(value.tv_sec) * 1'000'000'000ull +
	       static_cast<uint64_t>(value.tv_nsec);
#endif
}
} // namespace Detail

namespace {

constexpr size_t PhaseCount = static_cast<size_t>(Phase::Count);
constexpr size_t SubCount   = static_cast<size_t>(Sub::Count);

struct Shared {
	std::atomic<uint64_t>                          slots {0};
	std::atomic<uint64_t>                          total {0};
	std::atomic<uint64_t>                          total_cpu_ns {0};
	std::atomic<uint64_t>                          reads {0};
	std::atomic<uint64_t>                          bytes {0};
	std::array<std::atomic<uint64_t>, PhaseCount>  phase {};
	std::array<std::atomic<uint64_t>, SubCount>    sub {};
	std::array<std::atomic<uint64_t>, PhaseCount>  phase_cpu_ns {};
	std::array<std::atomic<uint64_t>, SubCount>    sub_cpu_ns {};
	std::atomic<uint64_t>                          frames {0};
	std::atomic<uint64_t>                          interval_ns {0};
	std::atomic<uint64_t>                          interval_tsc {0};
	std::atomic<bool>                              printing {false};
	std::atomic<bool>                              recording {false};
	std::atomic<uint64_t>                          generation {1};
};

Shared& GetShared() {
	static Shared shared;
	return shared;
}

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

void MaybePrint(Shared& g, bool force = false) {
	const auto now_ns  = NowNs();
	const auto now_tsc = Tsc();
	auto       begin   = g.interval_ns.load(std::memory_order_relaxed);
	if (begin == 0) {
		uint64_t expected = 0;
		if (g.interval_ns.compare_exchange_strong(expected, now_ns)) {
			g.interval_tsc.store(now_tsc, std::memory_order_relaxed);
		}
		return;
	}
	if ((!force && now_ns - begin < 10'000'000'000ull) || g.printing.exchange(true)) {
		return;
	}
	begin                = g.interval_ns.load(std::memory_order_relaxed);
	const auto begin_tsc = g.interval_tsc.load(std::memory_order_relaxed);
	g.interval_ns.store(now_ns, std::memory_order_relaxed);
	g.interval_tsc.store(now_tsc, std::memory_order_relaxed);
	const double us_per_tick = static_cast<double>(now_ns - begin) * 1e-3 /
	                           static_cast<double>(std::max<uint64_t>(1, now_tsc - begin_tsc));
	const auto   slots  = g.slots.exchange(0);
	const auto   frames = g.frames.exchange(0);
	if (slots == 0) {
		g.printing.store(false);
		return;
	}
	const double per    = us_per_tick / static_cast<double>(std::max<uint64_t>(1, slots));
	static const char* const phase_names[PhaseCount] = {
	    "reset", "vsprog", "psprog", "pslookup", "psmat", "psbind", "vslookup",
	    "vsmat", "vsbind", "finish", "cert", "runkey", "plan", "complete"};
	static const char* const sub_names[SubCount] = {"reads", "srt", "buffers", "images",
	                                                "samplers"};
	const double fcount = static_cast<double>(std::max<uint64_t>(1, frames));
	const double scount = static_cast<double>(std::max<uint64_t>(1, slots));
	const double total_wall = static_cast<double>(g.total.exchange(0)) * per;
	const double total_cpu = static_cast<double>(g.total_cpu_ns.exchange(0)) * 1e-3 / scount;
	char         line[512];
	std::snprintf(line, sizeof(line),
	              "PrepPhases %.0fs: frames %" PRIu64 " slots %" PRIu64
	              " (%.0f/f) total w/c/off %.2f/%.2f/%.2f us/slot (%.1f ms/f) reads %.1f/slot %.0f B/slot |",
	              static_cast<double>(now_ns - begin) * 1e-9, frames, slots,
	              static_cast<double>(slots) / fcount, total_wall, total_cpu,
	              std::max(0.0, total_wall - total_cpu),
	              total_wall * static_cast<double>(slots) * 1e-3 / fcount,
	              static_cast<double>(g.reads.exchange(0)) / scount,
	              static_cast<double>(g.bytes.exchange(0)) / scount);
	std::string text(line);
	for (size_t i = 0; i < PhaseCount; i++) {
		const double wall = static_cast<double>(g.phase[i].exchange(0)) * per;
		const double cpu = static_cast<double>(g.phase_cpu_ns[i].exchange(0)) * 1e-3 / scount;
		std::snprintf(line, sizeof(line), " %s %.2f/%.2f/%.2f", phase_names[i], wall, cpu,
		              std::max(0.0, wall - cpu));
		text += line;
	}
	text += " | sub";
	for (size_t i = 0; i < SubCount; i++) {
		const double wall = static_cast<double>(g.sub[i].exchange(0)) * per;
		const double cpu = static_cast<double>(g.sub_cpu_ns[i].exchange(0)) * 1e-3 / scount;
		std::snprintf(line, sizeof(line), " %s %.2f/%.2f/%.2f", sub_names[i], wall, cpu,
		              std::max(0.0, wall - cpu));
		text += line;
	}
	std::printf("%s\n", text.c_str());
	std::fflush(stdout);
	g.printing.store(false);
}

} // namespace

namespace Detail {
bool IsRecording() noexcept {
	return GetShared().recording.load(std::memory_order_acquire);
}

uint64_t CaptureGeneration() noexcept {
	return GetShared().generation.load(std::memory_order_acquire);
}

void SetRecording(bool enabled) noexcept {
	auto& g = GetShared();
	if (enabled) {
		if (g.recording.load(std::memory_order_acquire)) return;
		g.generation.fetch_add(1, std::memory_order_acq_rel);
		g.slots.store(0); g.total.store(0); g.total_cpu_ns.store(0);
		g.reads.store(0); g.bytes.store(0); g.frames.store(0);
		for (auto& value: g.phase) value.store(0);
		for (auto& value: g.sub) value.store(0);
		for (auto& value: g.phase_cpu_ns) value.store(0);
		for (auto& value: g.sub_cpu_ns) value.store(0);
		g.interval_ns.store(0); g.interval_tsc.store(0);
		g.recording.store(true, std::memory_order_release);
		std::printf("PrepPhases recording START (F2 to stop)\\n");
		std::fflush(stdout);
	} else {
		if (!g.recording.exchange(false, std::memory_order_acq_rel)) return;
		g.generation.fetch_add(1, std::memory_order_acq_rel);
		MaybePrint(g, true);
		std::printf("PrepPhases recording STOP\\n");
		std::fflush(stdout);
	}
}

bool ToggleRecording() noexcept {
	const bool enabled = !IsRecording();
	SetRecording(enabled);
	return enabled;
}

void Flush(ThreadState& state) {
	auto& g = GetShared();
	if (!g.recording.load(std::memory_order_acquire) ||
	    state.generation != g.generation.load(std::memory_order_acquire)) return;
	g.slots.fetch_add(16, std::memory_order_relaxed);
	g.total.fetch_add(state.total, std::memory_order_relaxed);
	g.total_cpu_ns.fetch_add(state.total_cpu_ns, std::memory_order_relaxed);
	g.reads.fetch_add(state.reads, std::memory_order_relaxed);
	g.bytes.fetch_add(state.bytes, std::memory_order_relaxed);
	state.total = state.total_cpu_ns = state.reads = state.bytes = 0;
	for (size_t i = 0; i < PhaseCount; i++) {
		g.phase[i].fetch_add(state.phase[i], std::memory_order_relaxed);
		g.phase_cpu_ns[i].fetch_add(state.phase_cpu_ns[i], std::memory_order_relaxed);
		state.phase[i] = state.phase_cpu_ns[i] = 0;
	}
	for (size_t i = 0; i < SubCount; i++) {
		g.sub[i].fetch_add(state.sub[i], std::memory_order_relaxed);
		g.sub_cpu_ns[i].fetch_add(state.sub_cpu_ns[i], std::memory_order_relaxed);
		state.sub[i] = state.sub_cpu_ns[i] = 0;
	}
	MaybePrint(g);
}
} // namespace Detail

void NoteFrame() {
	if (Enabled()) {
		GetShared().frames.fetch_add(1, std::memory_order_relaxed);
	}
}

} // namespace Common::PrepPhases
