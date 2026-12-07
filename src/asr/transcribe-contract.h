#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace localvocal::asr {
constexpr size_t transcribe_sample_rate = 16000;
constexpr size_t transcribe_max_frames = 30 * transcribe_sample_rate;
constexpr size_t transcribe_max_text_bytes = 8192;
constexpr size_t transcribe_max_reply_bytes = 65536;
constexpr std::string_view transcribe_pin = "60f6f8598257a6918ca54c8c703817e2b7ea85cf";
constexpr std::string_view transcribe_managed_pin = "af4ea6d44ebf23ab6b70b6d698b8bb50d2ec3982";
inline bool valid_transcribe_language(std::string_view language)
{
	return language == "ko" || language == "en";
}
inline bool valid_transcribe_id(std::string_view value)
{
	if (value.empty() || value.size() > 100)
		return false;
	for (unsigned char c : value)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
			return false;
	return true;
}
inline bool valid_transcribe_secret(std::string_view token)
{
	if (token.size() != 64)
		return false;
	for (char c : token)
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			return false;
	return true;
}
inline bool valid_transcribe_commit(std::string_view value, bool managed = false)
{
	const auto pin = managed ? transcribe_managed_pin : transcribe_pin;
	return value.size() >= 7 && value.size() <= pin.size() &&
	       pin.substr(0, value.size()) == value;
}
inline std::string pcm16le(const float *pcm, size_t frames)
{
	if (!pcm || !frames || frames > transcribe_max_frames)
		return {};
	std::string bytes;
	bytes.reserve(frames * 2);
	for (size_t i = 0; i < frames; ++i) {
		const float sample = std::isfinite(pcm[i]) ? std::clamp(pcm[i], -1.0f, 1.0f) : 0.0f;
		const auto value = static_cast<uint16_t>(static_cast<int16_t>(std::lround(sample * 32767.0f)));
		bytes.push_back(static_cast<char>(value & 255u));
		bytes.push_back(static_cast<char>(value >> 8));
	}
	return bytes;
}
struct TranscribeConfig {
	std::string language, model, token;
	int port = 0, timeout_ms = 5000;
	bool managed = false;
	bool valid() const
	{
		return valid_transcribe_language(language) && valid_transcribe_id(model) &&
		       valid_transcribe_secret(token) && port >= 1024 && port <= 65535 &&
		       timeout_ms >= 1000 && timeout_ms <= 10000;
	}
	bool operator==(const TranscribeConfig &other) const
	{
		return language == other.language && model == other.model &&
		       token == other.token && port == other.port && timeout_ms == other.timeout_ms && managed == other.managed;
	}
};
} // namespace localvocal::asr
