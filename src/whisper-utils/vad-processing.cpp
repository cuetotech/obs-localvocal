
#include <util/profiler.hpp>

#include "transcription-filter-data.h"

#include "vad-processing.h"
#include "transcription-filter-utils.h"
#include <algorithm>

#ifdef _WIN32
#define NOMINMAX
#include <Windows.h>
#endif

// Milestones are emitted by the ASR worker, never by the audio callback.
// Receipt time measures OBS callback admission, not physical microphone onset.
void report_asr_resume_milestone(transcription_filter_data *gf, uint64_t &last_epoch,
				 const char *stage)
{
	if (!gf->asr_resume_receipt_ns || !asr_batch_current(gf) ||
	    !localvocal::asr_resume_milestone_due(gf->cloud_audio_epoch_enabled.load(),
						 gf->asr_batch_pause_epoch, last_epoch))
		return;
	const auto now = localvocal::steady_now_ns();
	obs_log(LOG_INFO,
		"ASR resume milestone: filter=%llu epoch=%llu generation=%llu stage=%s first_packet_ns=%llu steady_ns=%llu since_packet_ms=%llu",
		static_cast<unsigned long long>(gf->audit_filter_instance),
		static_cast<unsigned long long>(gf->asr_batch_pause_epoch),
		static_cast<unsigned long long>(gf->asr_batch_generation), stage,
		static_cast<unsigned long long>(gf->asr_resume_receipt_ns),
		static_cast<unsigned long long>(now),
		static_cast<unsigned long long>(localvocal::ordered_duration(
			gf->asr_resume_receipt_ns, now).value_or(0) / localvocal::ns_per_ms));
}

// Extract only complete packets whose PCM fits the work buffer. The batch
// cursor is independent of the retained resampled-buffer cursor.
int get_data_from_buf_and_resample(transcription_filter_data *gf)
{
	localvocal::AudioPacketBatch batch;
	{
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		const bool cloud_enabled = gf->cloud_audio_epoch_enabled.load();
		const auto epoch = localvocal_translation_epoch();
		if (gf->clear_buffers.load() || gf->input_buffers[0].size == 0 ||
		    (cloud_enabled && !localvocal::cloud_audio_epoch_matches(gf->audio_pause_epoch, epoch)))
			return 1;
		const size_t limit = (std::min)(gf->frames,
			static_cast<size_t>(gf->sample_rate) * 10);
		const size_t info_size = sizeof(transcription_filter_audio_info);
		while (gf->info_buffer.size >= info_size) {
			transcription_filter_audio_info info{};
			deque_pop_front(&gf->info_buffer, &info, info_size);
			if (!batch.append(info.timestamp_offset_ns, info.frames, gf->sample_rate, limit)) {
				deque_push_front(&gf->info_buffer, &info, info_size);
				break;
			}
		}
		if (!batch.frames || batch.frames > gf->input_buffers[0].size / sizeof(float)) {
			obs_log(LOG_WARNING, "ASR input packet metadata mismatch; resetting audio queue");
			discard_audio_input_locked(gf);
			return 1;
		}
		gf->asr_batch_generation = gf->caption_generation.load();
		gf->asr_batch_pause_epoch = gf->audio_pause_epoch;
		gf->asr_resume_receipt_ns = gf->audio_resume_receipt_ns;
		for (size_t c = 0; c < gf->channels; ++c) {
			memset(gf->copy_buffers[c], 0, gf->frames * sizeof(float));
			deque_pop_front(&gf->input_buffers[c], gf->copy_buffers[c],
					static_cast<size_t>(batch.frames) * sizeof(float));
		}
	}
	gf->last_num_frames = static_cast<size_t>(batch.frames);
	float *resampled[MAX_PREPROC_CHANNELS]{};
	uint32_t frames = 0;
	uint64_t delay_ns = 0;
	{
		ProfileScope("resample");
		if (!gf->resampler_to_whisper ||
		    !audio_resampler_resample(gf->resampler_to_whisper, (uint8_t **)resampled,
					     &frames, &delay_ns, (const uint8_t **)gf->copy_buffers,
					     static_cast<uint32_t>(batch.frames))) {
			obs_log(LOG_WARNING, "ASR resampling failed; resetting audio continuity");
			std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
			discard_audio_input_locked(gf);
			return 1;
		}
	}
	// A pause/resume while resampling invalidates this copied batch. The worker
	// will reset the resampler, VAD and retained PCM before its next batch.
	if (!asr_batch_current(gf))
		return 1;
	// The first input sample anchors this continuous resampling run. Actual
	// output sample counts account for resampler delay and retained windows.
	gf->resampled_clock.append(batch.span.start, frames);
	if (frames) {
		deque_push_back(&gf->resampled_buffer, resampled[0],
				static_cast<size_t>(frames) * sizeof(float));
		report_asr_resume_milestone(gf, gf->asr_resume_batch_reported, "first_resampled_pcm");
	}
	return 0;
}

bool reset_asr_resampler(transcription_filter_data *gf)
{
	resample_info src{}, dst{};
	src.samples_per_sec = gf->sample_rate;
	src.format = AUDIO_FORMAT_FLOAT_PLANAR;
	src.speakers = convert_speaker_layout(static_cast<uint8_t>(gf->channels));
	dst.samples_per_sec = WHISPER_SAMPLE_RATE;
	dst.format = AUDIO_FORMAT_FLOAT_PLANAR;
	dst.speakers = SPEAKERS_MONO;
	auto *replacement = audio_resampler_create(&dst, &src);
	if (!replacement) {
		obs_log(LOG_ERROR, "ASR resampler reset failed; audio will be retried at the next reset");
		return false;
	}
	if (gf->resampler_to_whisper)
		audio_resampler_destroy(gf->resampler_to_whisper);
	gf->resampler_to_whisper = replacement;
	gf->resampled_clock.reset();
	return true;
}

// Consume matching PCM and timing, including samples retained from earlier batches.
static std::optional<localvocal::AudioSpan> take_resampled(transcription_filter_data *gf,
							std::vector<float> &samples, size_t count)
{
	auto span = gf->resampled_clock.consume(count, WHISPER_SAMPLE_RATE);
	if (!span || count > gf->resampled_buffer.size / sizeof(float)) {
		obs_log(LOG_WARNING, "ASR resampled timing mismatch; resetting audio continuity");
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		discard_audio_input_locked(gf);
		return std::nullopt;
	}
	samples.resize(count);
	if (count)
		deque_pop_front(&gf->resampled_buffer, samples.data(), count * sizeof(float));
	return span;
}

vad_state vad_disabled_segmentation(transcription_filter_data *gf, vad_state state)
{
	if (get_data_from_buf_and_resample(gf) != 0) {
		if (asr_batch_current(gf) && gf->whisper_buffer.size > 0) {
			run_inference_and_callbacks(gf, state.start_ts_offest_ms,
						    state.end_ts_offset_ms, VAD_STATE_WAS_OFF);
			state = {false, state.end_ts_offset_ms, state.end_ts_offset_ms, 0};
		}
		return state;
	}
	const bool continuing = gf->whisper_buffer.size > 0;
	std::vector<float> samples;
	const auto count = gf->resampled_buffer.size / sizeof(float);
	if (!count)
		return state;
	const auto span = take_resampled(gf, samples, count);
	if (!span)
		return state;
	if (!continuing) {
		state.start_ts_offest_ms = span->start / localvocal::ns_per_ms;
		state.last_partial_segment_end_ts = 0;
	}
	state.end_ts_offset_ms = span->end / localvocal::ns_per_ms;
	deque_push_back(&gf->whisper_buffer, samples.data(), count * sizeof(float));
	const bool partial = gf->whisper_buffer.size / sizeof(float) <
		static_cast<uint64_t>(gf->segment_duration) * WHISPER_SAMPLE_RATE / 1000;
	if (partial) {
		if (gf->partial_transcription &&
		    localvocal::partial_elapsed(state.start_ts_offest_ms, state.end_ts_offset_ms,
						state.last_partial_segment_end_ts) >
			    static_cast<uint64_t>(gf->partial_latency)) {
			state.last_partial_segment_end_ts = state.end_ts_offset_ms;
			run_inference_and_callbacks(gf, state.start_ts_offest_ms,
						    state.end_ts_offset_ms, VAD_STATE_PARTIAL);
		}
		return state;
	}
	run_inference_and_callbacks(gf, state.start_ts_offest_ms, state.end_ts_offset_ms,
				    VAD_STATE_WAS_OFF);
	return {false, state.end_ts_offset_ms, state.end_ts_offset_ms, 0};
}

vad_state vad_based_segmentation(transcription_filter_data *gf, vad_state last_vad_state)
{
	if (get_data_from_buf_and_resample(gf) != 0)
		return last_vad_state;

	const size_t window = gf->vad->get_window_size_samples();
	const size_t windows = gf->resampled_buffer.size / sizeof(float) / window;
	if (windows < 8)
		return last_vad_state;
	std::vector<float> vad_input;
	const auto batch = take_resampled(gf, vad_input, windows * window);
	if (!batch || !asr_batch_current(gf))
		return last_vad_state;
	{
		ProfileScope("vad->process");
		gf->vad->process(vad_input, !last_vad_state.vad_on);
	}
	if (!asr_batch_current(gf))
		return last_vad_state;
	const auto start_ms = batch->start / localvocal::ns_per_ms;
	const auto end_ms = batch->end / localvocal::ns_per_ms;
	vad_state current = {false, start_ms, end_ms, 0};
	const auto stamps = gf->vad->get_speech_timestamps();
	if (stamps.empty()) {
		if (last_vad_state.vad_on && gf->whisper_buffer.size > 0)
			run_inference_and_callbacks(gf, last_vad_state.start_ts_offest_ms,
						    last_vad_state.end_ts_offset_ms, VAD_STATE_WAS_ON);
		if (gf->enable_audio_chunks_callback)
			audio_chunk_callback(gf, vad_input.data(), vad_input.size(), VAD_STATE_IS_OFF,
					     {DETECTION_RESULT_SILENCE, "[silence]", start_ms, end_ms, {}});
		return current;
	}

	for (size_t i = 0; i < stamps.size(); ++i) {
		if (!asr_batch_current(gf))
			return current;
		// Preserve the original sample selection/pre-roll policy.
		const int first = i > 0 ? stamps[i - 1].end :
			(std::max)(0, stamps[i].start - WHISPER_SAMPLE_RATE / 10);
		const int end = stamps[i].end;
		if (first < 0 || end <= first || static_cast<size_t>(end) > vad_input.size()) {
			obs_log(LOG_WARNING, "ASR VAD returned an invalid sample range; resetting audio continuity");
			std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
			discard_audio_input_locked(gf);
			return current;
		}
		const bool continuing = gf->whisper_buffer.size > 0;
		const auto span = localvocal::speech_span(batch->start,
			static_cast<uint64_t>(first), static_cast<uint64_t>(end), WHISPER_SAMPLE_RATE,
			continuing ? std::optional<uint64_t>(last_vad_state.start_ts_offest_ms) : std::nullopt);
		current = {true, span.start, span.end,
			   continuing ? last_vad_state.last_partial_segment_end_ts : 0};
		report_asr_resume_milestone(gf, gf->asr_resume_vad_reported, "first_vad_speech_detected");
		deque_push_back(&gf->whisper_buffer, vad_input.data() + first,
				static_cast<size_t>(end - first) * sizeof(float));

		if (static_cast<size_t>(end) < vad_input.size()) {
			run_inference_and_callbacks(gf, current.start_ts_offest_ms, current.end_ts_offset_ms,
						    last_vad_state.vad_on ? VAD_STATE_WAS_ON : VAD_STATE_WAS_OFF);
			current = {false, span.end, span.end, 0};
			last_vad_state = current;
			continue;
		}
		if (gf->sermon_mode && gf->whisper_buffer.size / sizeof(float) >=
				static_cast<size_t>(gf->segment_duration) * WHISPER_SAMPLE_RATE / 1000) {
			run_inference_and_callbacks(gf, current.start_ts_offest_ms, current.end_ts_offset_ms,
						    VAD_STATE_WAS_ON);
			// VAD remains hot, but the next PCM segment has its own start.
			current.start_ts_offest_ms = current.end_ts_offset_ms;
			current.last_partial_segment_end_ts = 0;
		} else if (gf->partial_transcription &&
			   localvocal::partial_elapsed(current.start_ts_offest_ms, current.end_ts_offset_ms,
						       current.last_partial_segment_end_ts) >
				   static_cast<uint64_t>(gf->partial_latency)) {
			current.last_partial_segment_end_ts = current.end_ts_offset_ms;
			run_inference_and_callbacks(gf, current.start_ts_offest_ms, current.end_ts_offset_ms,
						    VAD_STATE_PARTIAL);
		}
		last_vad_state = current;
	}
	return current;
}

vad_state hybrid_vad_segmentation(transcription_filter_data *gf, vad_state state)
{
	if (get_data_from_buf_and_resample(gf) != 0)
		return state;
	const bool continuing = gf->whisper_buffer.size > 0;
	const size_t count = gf->resampled_buffer.size / sizeof(float);
	if (!count)
		return state;
	std::vector<float> samples;
	const auto span = take_resampled(gf, samples, count);
	if (!span)
		return state;
	if (!continuing) {
		state.start_ts_offest_ms = span->start / localvocal::ns_per_ms;
		state.last_partial_segment_end_ts = 0;
	}
	state.end_ts_offset_ms = span->end / localvocal::ns_per_ms;
	deque_push_back(&gf->whisper_buffer, samples.data(), count * sizeof(float));
	if (localvocal::ordered_duration(state.start_ts_offest_ms, state.end_ts_offset_ms)
			.value_or(0) >= static_cast<uint64_t>(gf->segment_duration)) {
		run_inference_and_callbacks(gf, state.start_ts_offest_ms, state.end_ts_offset_ms,
					    VAD_STATE_WAS_ON);
		state.start_ts_offest_ms = state.end_ts_offset_ms;
		state.last_partial_segment_end_ts = 0;
		return state;
	}
	if (gf->partial_transcription &&
	    localvocal::partial_elapsed(state.start_ts_offest_ms, state.end_ts_offset_ms,
					state.last_partial_segment_end_ts) >
		    static_cast<uint64_t>(gf->partial_latency)) {
		state.last_partial_segment_end_ts = state.end_ts_offset_ms;
		std::vector<float> vad_input(gf->whisper_buffer.size / sizeof(float));
		deque_peek_front(&gf->whisper_buffer, vad_input.data(), vad_input.size() * sizeof(float));
		{
			ProfileScope("vad->process");
			gf->vad->process(vad_input, true);
		}
		if (!gf->vad->get_speech_timestamps().empty()) {
			run_inference_and_callbacks(gf, state.start_ts_offest_ms, state.end_ts_offset_ms,
						    VAD_STATE_PARTIAL);
		} else {
			const size_t keep = (std::min)(gf->whisper_buffer.size,
				static_cast<size_t>(WHISPER_SAMPLE_RATE / 4) * sizeof(float));
			deque_pop_front(&gf->whisper_buffer, nullptr, gf->whisper_buffer.size - keep);
			const auto kept_ns = localvocal::frames_to_ns(keep / sizeof(float), WHISPER_SAMPLE_RATE);
			state.start_ts_offest_ms =
				localvocal::ordered_duration(span->end >= kept_ns ? kept_ns : span->end,
							     span->end).value_or(0) / localvocal::ns_per_ms;
		}
	}
	return state;
}

void initialize_vad(transcription_filter_data *gf, const char *silero_vad_model_file)
{
	// initialize Silero VAD
#ifdef _WIN32
	// convert mbstring to wstring
	int count = MultiByteToWideChar(CP_UTF8, 0, silero_vad_model_file,
					strlen(silero_vad_model_file), NULL, 0);
	std::wstring silero_vad_model_path(count, 0);
	MultiByteToWideChar(CP_UTF8, 0, silero_vad_model_file, strlen(silero_vad_model_file),
			    &silero_vad_model_path[0], count);
	obs_log(gf->log_level, "Create silero VAD: %S", silero_vad_model_path.c_str());
#else
	std::string silero_vad_model_path = silero_vad_model_file;
	obs_log(gf->log_level, "Create silero VAD: %s", silero_vad_model_path.c_str());
#endif
	// roughly following https://github.com/SYSTRAN/faster-whisper/blob/master/faster_whisper/vad.py
	// for silero vad parameters
	gf->vad.reset(new VadIterator(silero_vad_model_path, WHISPER_SAMPLE_RATE, 32, 0.5f, 100,
				      100, 100));
}
