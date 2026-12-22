#include "common/prepPhases.h"

#include <cstdio>
#include <mutex>

namespace Common::PrepPhases {

namespace {
std::mutex g_log_mutex;
bool AppendLog(const char* line) {
	std::scoped_lock lock(g_log_mutex);
	if (auto* file = std::fopen("chad_tschippidi.log", "a")) {
		std::fprintf(file, "%s\\n", line);
		std::fclose(file);
		return true;
	}
	return false;
}
bool g_recording = false;
} // namespace

void ToggleRecording() noexcept {
	if (!g_recording) {
		if (AppendLog("=== recording started ===")) {
			g_recording = true;
		}
	} else {
		g_recording = false;
		AppendLog("=== recording stopped ===");
	}
}

bool RecordingEnabled() noexcept {
	return g_recording;
}

} // namespace Common::PrepPhases
