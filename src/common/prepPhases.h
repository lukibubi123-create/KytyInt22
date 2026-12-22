#ifndef KYTY_COMMON_PREPPHASES_H_
#define KYTY_COMMON_PREPPHASES_H_

#include <cstdint>

namespace Common::PrepPhases {

enum class Phase : uint8_t {
	Reset, VsProgram, PsProgram, PsLookup, PsMaterialize, PsBind, VsLookup,
	VsMaterialize, VsBind, Finish, Certificate, RunKey, Plan, Complete, Count
};

enum class Sub : uint8_t { Reads, SrtRefresh, Buffers, Images, Samplers, Count };

// PrepPhases instrumentation is intentionally compiled out. Keep the call-site API
// so renderer code remains untouched and these hooks compile to no-ops.
[[nodiscard]] inline bool Enabled() noexcept { return false; }
inline void Begin() noexcept {}
inline void Mark(Phase) noexcept {}
inline void End(Phase) noexcept {}
[[nodiscard]] inline uint64_t SubStart() noexcept { return 0; }
inline void SubAdd(Sub, uint64_t) noexcept {}
inline void NoteRead(uint64_t) noexcept {}
inline void NoteFrame() noexcept {}

void ToggleRecording() noexcept;
[[nodiscard]] bool RecordingEnabled() noexcept;

} // namespace Common::PrepPhases

#endif // KYTY_COMMON_PREPPHASES_H_
