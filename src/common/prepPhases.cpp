#include "common/prepPhases.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace Common::PrepPhases {

namespace {
constexpr size_t PhaseCount = static_cast<size_t>(Phase::Count);
constexpr size_t SubCount = static_cast<size_t>(Sub::Count);

struct Shared {
    std::array<std::atomic<uint64_t>, PhaseCount> phase {};
    std::array<std::atomic<uint64_t>, SubCount> sub {};
    std::atomic<uint64_t> slots {0};
    std::atomic<uint64_t> frames {0};
    std::atomic<uint64_t> interval_ns {0};
    std::atomic<uint64_t> interval_tsc {0};
    std::atomic<bool> printing {false};
    std::atomic<bool> recording {false};
    std::atomic<uint64_t> generation {1};
};

Shared& GetShared() {
    static Shared shared;
    return shared;
}

std::mutex& LogMutex() {
    static std::mutex mutex;
    return mutex;
}

std::ofstream& LogFile() {
    static std::ofstream file;
    return file;
}

void WriteLogLine(const std::string& line) {
    std::scoped_lock lock(LogMutex());
    auto& file = LogFile();
    if (file.is_open()) {
        file << line << '\n';
        file.flush();
    }
}

bool OpenLogFile() noexcept {
    try {
        const auto directory = std::filesystem::current_path() / "Logs";
        std::filesystem::create_directories(directory);
        std::scoped_lock lock(LogMutex());
        auto& file = LogFile();
        if (file.is_open()) file.close();
        file.open(directory / "hybrid-run.out.log", std::ios::out | std::ios::app);
        return file.is_open();
    } catch (...) {
        return false;
    }
}

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void MaybeWrite(Shared& g, bool force = false) {
    const auto now_ns = NowNs();
    const auto now_tsc = Tsc();
    auto begin = g.interval_ns.load(std::memory_order_relaxed);
    if (begin == 0) {
        uint64_t expected = 0;
        if (g.interval_ns.compare_exchange_strong(expected, now_ns)) {
            g.interval_tsc.store(now_tsc, std::memory_order_relaxed);
        }
        return;
    }
    if ((!force && now_ns - begin < 10'000'000'000ull) ||
        g.printing.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    begin = g.interval_ns.load(std::memory_order_relaxed);
    const auto begin_tsc = g.interval_tsc.load(std::memory_order_relaxed);
    g.interval_ns.store(now_ns, std::memory_order_relaxed);
    g.interval_tsc.store(now_tsc, std::memory_order_relaxed);

    const auto slots = g.slots.exchange(0, std::memory_order_relaxed);
    const auto frames = g.frames.exchange(0, std::memory_order_relaxed);
    if (slots == 0) {
        g.printing.store(false, std::memory_order_release);
        return;
    }

    const double us_per_tick =
        static_cast<double>(now_ns - begin) * 1e-3 /
        static_cast<double>(std::max<uint64_t>(1, now_tsc - begin_tsc));
    const double per = us_per_tick / static_cast<double>(slots);
    static constexpr const char* phase_names[PhaseCount] = {
        "reset", "vsprog", "psprog", "pslookup", "psmat", "psbind", "vslookup",
        "vsmat", "vsbind", "finish", "cert", "runkey", "plan", "complete"};
    static constexpr const char* sub_names[SubCount] = {
        "reads", "srt", "buffers", "images", "samplers"};

    char line[256];
    std::snprintf(line, sizeof(line),
                  "PrepPhases: frames=%" PRIu64 " slots=%" PRIu64 " avg=%.1f slots/frame",
                  frames, slots, static_cast<double>(slots) /
                      static_cast<double>(std::max<uint64_t>(1, frames)));
    std::string output(line);
    output += " | phase us/slot:";
    for (size_t i = 0; i < PhaseCount; ++i) {
        const double value = static_cast<double>(g.phase[i].exchange(0, std::memory_order_relaxed)) * per;
        std::snprintf(line, sizeof(line), " %s=%.2f", phase_names[i], value);
        output += line;
    }
    output += " | sub us/slot:";
    for (size_t i = 0; i < SubCount; ++i) {
        const double value = static_cast<double>(g.sub[i].exchange(0, std::memory_order_relaxed)) * per;
        std::snprintf(line, sizeof(line), " %s=%.2f", sub_names[i], value);
        output += line;
    }
    WriteLogLine(output);
    g.printing.store(false, std::memory_order_release);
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
        g.slots.store(0, std::memory_order_relaxed);
        g.frames.store(0, std::memory_order_relaxed);
        for (auto& value : g.phase) value.store(0, std::memory_order_relaxed);
        for (auto& value : g.sub) value.store(0, std::memory_order_relaxed);
        g.interval_ns.store(0, std::memory_order_relaxed);
        g.interval_tsc.store(0, std::memory_order_relaxed);
        const bool opened = OpenLogFile();
        g.recording.store(true, std::memory_order_release);
        WriteLogLine(opened ? "PrepPhases recording START" :
                              "PrepPhases recording START (ERROR: could not open Logs/hybrid-run.out.log)");
    } else {
        if (!g.recording.exchange(false, std::memory_order_acq_rel)) return;
        g.generation.fetch_add(1, std::memory_order_acq_rel);
        MaybeWrite(g, true);
        WriteLogLine("PrepPhases recording STOP");
        std::scoped_lock lock(LogMutex());
        if (LogFile().is_open()) LogFile().close();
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
    for (size_t i = 0; i < PhaseCount; ++i) {
        g.phase[i].fetch_add(state.phase[i], std::memory_order_relaxed);
        state.phase[i] = 0;
    }
    for (size_t i = 0; i < SubCount; ++i) {
        g.sub[i].fetch_add(state.sub[i], std::memory_order_relaxed);
        state.sub[i] = 0;
    }
    state.total = 0;
    state.reads = 0;
    state.bytes = 0;
    MaybeWrite(g);
}
} // namespace Detail

void NoteFrame() {
    if (Enabled()) {
        GetShared().frames.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace Common::PrepPhases
