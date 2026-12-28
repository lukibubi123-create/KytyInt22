#ifndef KYTY_GRAPHICS_PRESENTATION_WINDOW_LATENCY_INTERVAL_H_
#define KYTY_GRAPHICS_PRESENTATION_WINDOW_LATENCY_INTERVAL_H_

#include <cstdint>
#include <optional>

namespace Libs::Graphics::LowLatency {

struct LatencyInterval {
	void Record(uint64_t start_us, uint64_t end_us) {
		if (start_us != 0 && end_us >= start_us) {
			sum_us += end_us - start_us;
			++samples;
		}
	}

	[[nodiscard]] std::optional<double> AverageMs() const {
		if (samples == 0) {
			return std::nullopt;
		}
		return static_cast<double>(sum_us) / samples / 1000.0;
	}

	uint64_t sum_us  = 0;
	uint32_t samples = 0;
};

} // namespace Libs::Graphics::LowLatency

#endif // KYTY_GRAPHICS_PRESENTATION_WINDOW_LATENCY_INTERVAL_H_
