#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <string_view>

namespace localvocal::asr {
enum class Backend { Whisper, Nemo };
inline Backend backend_from_setting(std::string_view s)
{
	return s == "nemo" ? Backend::Nemo : Backend::Whisper;
}
inline std::string_view locale(std::string_view language)
{
	if (language == "ko") return "ko-KR";
	if (language == "en") return "en-US";
	return {}; // Pinned server events lack detected-language metadata.
}
inline bool valid_chunk(int ms) { return ms == 80 || ms == 160 || ms == 320 || ms == 560; }
inline int16_t pcm16(float f)
{
	if (!std::isfinite(f)) return 0;
	return static_cast<int16_t>(std::lround(std::clamp(f, -1.0f, 1.0f) * 32767.0f));
}
constexpr std::string_view model_id = "somang-nemotron-3.5-q8";
constexpr std::string_view path = "/v1/audio/transcriptions/realtime";
constexpr std::size_t max_message = 256 * 1024;
// Pinned server reports audio_processed in seconds, monotonically per stream.
// Reject repeated/out-of-order finals; never equate inference time with speech time.
inline uint64_t final_end_ms(double seconds, uint64_t sent_ms, uint64_t previous_ms)
{
	if (!std::isfinite(seconds) || seconds <= 0 || seconds > 86400)
		return 0;
	const auto ms = static_cast<uint64_t>(std::llround(seconds * 1000.0));
	if (ms <= previous_ms || (ms > sent_ms && ms - sent_ms > 160))
		return 0;
	return std::min(ms, sent_ms) > previous_ms ? std::min(ms, sent_ms) : 0;
}
}
