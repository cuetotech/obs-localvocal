#pragma once
#include "transcribe-contract.h"
#include <optional>
struct transcription_filter_data;
struct obs_data;
namespace localvocal::asr {
TranscribeConfig read_transcribe_settings(obs_data *settings);
std::optional<std::string> request_transcription(transcription_filter_data *gf,
	const float *pcm, size_t frames, uint64_t generation);
}
