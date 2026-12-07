#pragma once
#include "transcribe-contract.h"
#include <optional>
struct transcription_filter_data;
struct obs_data;
namespace localvocal::asr {
TranscribeConfig read_transcribe_settings(obs_data *settings);
// Only the owning ASR thread may call these lifecycle and I/O functions.
bool ensure_transcribe_worker(transcription_filter_data *gf);
void stop_transcribe_worker(transcription_filter_data *gf);
std::optional<std::string> request_transcription(transcription_filter_data *gf,
	const float *pcm,size_t frames,uint64_t generation);
}
