#include "common/prepPhases.h"

#include <atomic>
#include <cstdio>
#include <mutex>

namespace Common::PrepPhases {

namespace {
std::mutex g_log_mutex;
std::atomic<bool> g_recording {false};

bool AppendLog(const char* line) {
	std::scoped_lock lock(g_log_mutex);
	if (auto* file = std::fopen("chad_tschippidi.log", "a")) {
		std::fprintf(file, "%s\n", line);
		std::fclose(file);
		return true;
	}
	return false;
}
} // namespace

void ToggleRecording() noexcept {
	if (!g_recording.load(std::memory_order_acquire)) {
		if (AppendLog("=== recording started ===")) {
			g_recording.store(true, std::memory_order_release);
		}
	} else {
		g_recording.store(false, std::memory_order_release);
		AppendLog("=== recording stopped ===");
	}
}

bool RecordingEnabled() noexcept {
	return g_recording.load(std::memory_order_acquire);
}

} // namespace Common::PrepPhases
