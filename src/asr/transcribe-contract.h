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
constexpr uint32_t transcribe_error_frame = 0xffffffffu;
constexpr std::string_view transcribe_pin = "60f6f8598257a6918ca54c8c703817e2b7ea85cf";
inline bool valid_transcribe_language(std::string_view s) { return s == "ko" || s == "en"; }
inline bool valid_transcribe_sha(std::string_view s) {
	return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
inline bool valid_transcribe_commit(std::string_view s) {
	return s.size() >= 7 && s.size() <= transcribe_pin.size() && transcribe_pin.substr(0,s.size()) == s;
}
inline std::string frame_length(uint32_t n) {
	std::string b(4, '\0');
	for (unsigned i=0;i<4;++i) b[i]=static_cast<char>((n>>(8*i))&255u);
	return b;
}
inline uint32_t read_frame_length(const char *b) {
	uint32_t n=0;
	for(unsigned i=0;i<4;++i) n|=static_cast<uint32_t>(static_cast<unsigned char>(b[i]))<<(8*i);
	return n;
}
inline std::string pcm16le(const float *pcm,size_t frames) {
	if (!pcm || !frames || frames>transcribe_max_frames) return {};
	std::string b;
	b.reserve(frames*2);
	for(size_t i=0;i<frames;++i) {
		const float s=std::isfinite(pcm[i])?std::clamp(pcm[i],-1.0f,1.0f):0.0f;
		const auto v=static_cast<uint16_t>(static_cast<int16_t>(std::lround(s*32767.0f)));
		b.push_back(static_cast<char>(v&255u)); b.push_back(static_cast<char>(v>>8));
	}
	return b;
}
struct TranscribeConfig {
	std::string language,model,model_path,sha256,device,worker_path;
	int device_ordinal=0,timeout_ms=5000;
	bool valid() const {
		return valid_transcribe_language(language) && !model.empty() && !model_path.empty() &&
		       !worker_path.empty() && valid_transcribe_sha(sha256) &&
		       (device=="cpu"||device=="vulkan") && device_ordinal>=0 && device_ordinal<=15 &&
		       timeout_ms>=1000 && timeout_ms<=10000;
	}
	bool operator==(const TranscribeConfig &o) const {
		return language==o.language && model==o.model && model_path==o.model_path &&
		       sha256==o.sha256 && device==o.device && worker_path==o.worker_path &&
		       device_ordinal==o.device_ordinal && timeout_ms==o.timeout_ms;
	}
};
}
