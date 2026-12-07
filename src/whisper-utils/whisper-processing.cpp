#include <whisper.h>

#include <obs-module.h>

#include <util/profiler.hpp>

#include "plugin-support.h"
#include "transcription-filter-data.h"
#include "whisper-processing.h"
#include "whisper-utils.h"
#include "transcription-utils.h"

#ifdef _WIN32
#include <fstream>
#define NOMINMAX
#include <Windows.h>
#endif

#include "model-utils/model-find-utils.h"
#include "vad-processing.h"
#ifdef ENABLE_TRANSCRIBE_CPP
#include "asr/transcribe-client.h"
#endif

#include <algorithm>
#include <chrono>
#include <regex>

struct whisper_context *init_whisper_context(const std::string &model_path_in,
					     struct transcription_filter_data *gf)
{
	std::string model_path = model_path_in;

	obs_log(LOG_INFO, "Loading whisper model from %s", model_path.c_str());

	if (std::filesystem::is_directory(model_path)) {
		obs_log(LOG_INFO,
			"Model path is a directory, not a file, looking for .bin file in folder");
		// look for .bin file
		const std::string model_bin_file = find_model_file_in_folder(model_path);
		if (model_bin_file.empty()) {
			obs_log(LOG_ERROR, "Model bin file not found in folder: %s",
				model_path.c_str());
			return nullptr;
		}
		model_path = model_bin_file;
	}

	whisper_log_set(
		[](enum ggml_log_level level, const char *text, void *user_data) {
			UNUSED_PARAMETER(level);
			struct transcription_filter_data *ctx =
				static_cast<struct transcription_filter_data *>(user_data);
			// remove trailing newline
			char *text_copy = bstrdup(text);
			text_copy[strcspn(text_copy, "\n")] = 0;
			obs_log(ctx->log_level, "Whisper: %s", text_copy);
			bfree(text_copy);
		},
		gf);

	struct whisper_context_params cparams = whisper_context_default_params();

	if (gf->gpu_device < 0) {
		cparams.use_gpu = false;
		obs_log(LOG_INFO, "Using CPU for inference");
	} else {
		try {
			if (gf->gpu_device >= (int)gf->gpu_devices.size()) {
				obs_log(LOG_WARNING,
					"Invalid GPU device selected: %d. Using CPU for inference",
					cparams.gpu_device);
				cparams.use_gpu = false;
			} else {
				cparams.use_gpu = true;
				cparams.gpu_device = gf->gpu_device;
				obs_log(LOG_INFO, "Using GPU device %d (%s) for inference",
					cparams.gpu_device,
					gf->gpu_devices.at(cparams.gpu_device).device_name);
			}
		} catch (const std::exception &e) {
			obs_log(LOG_WARNING,
				"Error retrieving selected GPU device. Using CPU for inference. Error: %s",
				e.what());
			cparams.use_gpu = false;
		}
	}
	cparams.flash_attn = gf->enable_flash_attn;

	cparams.dtw_token_timestamps = gf->enable_token_ts_dtw;
	if (gf->enable_token_ts_dtw) {
		obs_log(LOG_INFO, "DTW token timestamps enabled");
		cparams.dtw_aheads_preset = WHISPER_AHEADS_TINY_EN;
		// cparams.dtw_n_top = 4;
	} else {
		obs_log(LOG_INFO, "DTW token timestamps disabled");
		cparams.dtw_aheads_preset = WHISPER_AHEADS_NONE;
	}

	struct whisper_context *ctx = nullptr;
	try {
#ifdef _WIN32
		// convert model path UTF8 to wstring (wchar_t) for whisper
		int count = MultiByteToWideChar(CP_UTF8, 0, model_path.c_str(),
						(int)model_path.length(), NULL, 0);
		std::wstring model_path_ws(count, 0);
		MultiByteToWideChar(CP_UTF8, 0, model_path.c_str(), (int)model_path.length(),
				    &model_path_ws[0], count);

		// Read model into buffer
		std::ifstream modelFile(model_path_ws, std::ios::binary);
		if (!modelFile.is_open()) {
			obs_log(LOG_ERROR, "Failed to open whisper model file %s",
				model_path.c_str());
			return nullptr;
		}
		modelFile.seekg(0, std::ios::end);
		const size_t modelFileSize = modelFile.tellg();
		modelFile.seekg(0, std::ios::beg);
		std::vector<char> modelBuffer(modelFileSize);
		modelFile.read(modelBuffer.data(), modelFileSize);
		modelFile.close();

		// Initialize whisper
		ctx = whisper_init_from_buffer_with_params(modelBuffer.data(), modelFileSize,
							   cparams);
#else
		ctx = whisper_init_from_file_with_params(model_path.c_str(), cparams);
#endif
	} catch (const std::exception &e) {
		obs_log(LOG_ERROR, "Exception while loading whisper model: %s", e.what());
		return nullptr;
	}
	if (ctx == nullptr) {
		obs_log(LOG_ERROR, "Failed to load whisper model");
		return nullptr;
	}

	obs_log(LOG_INFO, "Whisper model loaded: %s", whisper_print_system_info());
	return ctx;
}

struct DetectionResultWithText run_whisper_inference(struct transcription_filter_data *gf,
						     const float *pcm32f_data_,
						     size_t pcm32f_num_samples, uint64_t t0 = 0,
						     uint64_t t1 = 0,
						     int vad_state = VAD_STATE_WAS_OFF)
{
	if (gf == nullptr) {
		obs_log(LOG_ERROR, "run_whisper_inference: gf is null");
		return {DETECTION_RESULT_UNKNOWN, "", t0, t1, {}, ""};
	}

	std::lock_guard<std::mutex> settings_lock(gf->settings_mutex);
	if (pcm32f_data_ == nullptr || pcm32f_num_samples == 0) {
		obs_log(LOG_ERROR, "run_whisper_inference: pcm32f_data is null or size is 0");
		return {DETECTION_RESULT_UNKNOWN, "", t0, t1, {}, ""};
	}

	// if the time difference between t0 and t1 is less than 50 ms - skip
	if (t1 < t0 || t1 - t0 < 50) {
		obs_log(gf->log_level,
			"Time difference between t0 and t1 is less than 50 ms, skipping");
		return {DETECTION_RESULT_UNKNOWN, "", t0, t1, {}, ""};
	}

	obs_log(gf->log_level, "%s: processing %d samples, %.3f sec, %d threads", __func__,
		int(pcm32f_num_samples), float(pcm32f_num_samples) / WHISPER_SAMPLE_RATE,
		gf->whisper_params.n_threads);

	bool should_free_buffer = false;
	float *pcm32f_data = (float *)pcm32f_data_;
	size_t pcm32f_size = pcm32f_num_samples;

	// incoming duration in ms
	const uint64_t incoming_duration_ms =
		(uint64_t)(pcm32f_num_samples * 1000 / WHISPER_SAMPLE_RATE);

	if (pcm32f_num_samples < WHISPER_SAMPLE_RATE) {
		obs_log(gf->log_level,
			"Speech segment is less than 1 second, padding with white noise to 1 second");
		const size_t new_size = (size_t)(1.01f * (float)(WHISPER_SAMPLE_RATE));
		// create a new buffer and copy the data to it in the middle
		pcm32f_data = (float *)bzalloc(new_size * sizeof(float));

		// add low volume white noise
		const float noise_level = 0.01f;
		for (size_t i = 0; i < new_size; ++i) {
			pcm32f_data[i] =
				noise_level * ((float)rand() / (float)RAND_MAX * 2.0f - 1.0f);
		}

		memcpy(pcm32f_data + (new_size - pcm32f_num_samples) / 2, pcm32f_data_,
		       pcm32f_num_samples * sizeof(float));
		pcm32f_size = new_size;
		should_free_buffer = true;
	}

	// duration in ms
	const uint64_t whisper_duration_ms = (uint64_t)(pcm32f_size * 1000 / WHISPER_SAMPLE_RATE);

	std::lock_guard<std::mutex> lock(gf->whisper_ctx_mutex);
	if (gf->whisper_context == nullptr) {
		obs_log(LOG_WARNING, "whisper context is null");
		return {DETECTION_RESULT_UNKNOWN, "", t0, t1, {}, ""};
	}

	const auto saved_prompt = gf->whisper_params.initial_prompt;
	std::string context_prompt; // Must outlive whisper_full below.
	if (gf->n_context_sentences > 0 && !gf->last_transcription_sentence.empty()) {
		// set the initial prompt to the last transcription sentences (concatenated)
		context_prompt = gf->last_transcription_sentence[0];
		for (size_t i = 1; i < gf->last_transcription_sentence.size(); ++i) {
			context_prompt += " " + gf->last_transcription_sentence[i];
		}
		gf->whisper_params.initial_prompt = context_prompt.c_str();
		obs_log(gf->log_level, "Initial prompt: %s", gf->whisper_params.initial_prompt);
	}

	obs_log(gf->log_level, "Running whisper inference. single segment? %s",
		gf->whisper_params.single_segment ? "yes" : "no");

	// run the inference
	int whisper_full_result = -1;
	gf->whisper_params.duration_ms = (int)(whisper_duration_ms);
	try {
		// whisper_full_params whisper_params_tmp = whisper_full_default_params(whisper_sampling_strategy::WHISPER_SAMPLING_BEAM_SEARCH);
		// whisper_params_tmp.language = gf->whisper_params.language;
		// gf->whisper_params.no_timestamps = false;
		// whisper_params_tmp.print_progress = false;
		// whisper_params_tmp.print_timestamps = false;
		// whisper_params_tmp.split_on_word = true;
		// whisper_params_tmp.max_tokens = 100;
		// whisper_params_tmp.suppress_blank = false;
		// whisper_params_pretty_print(gf->whisper_params);
		// whisper_params_pretty_print(whisper_params_tmp);
		whisper_full_result = whisper_full(gf->whisper_context, gf->whisper_params,
						   pcm32f_data, (int)pcm32f_size);
	} catch (const std::exception &e) {
		gf->whisper_params.initial_prompt = saved_prompt;
		obs_log(LOG_ERROR, "Whisper exception: %s. Filter restart is required", e.what());
		whisper_free(gf->whisper_context);
		gf->whisper_context = nullptr;
		if (should_free_buffer) {
			bfree(pcm32f_data);
		}
		return {DETECTION_RESULT_UNKNOWN, "", t0, t1, {}, ""};
	}
	gf->whisper_params.initial_prompt = saved_prompt;
	if (should_free_buffer) {
		bfree(pcm32f_data);
	}

	std::string language = gf->whisper_params.language;
	if (gf->whisper_params.language == nullptr || strlen(gf->whisper_params.language) == 0 ||
	    strcmp(gf->whisper_params.language, "auto") == 0) {
		int lang_id = whisper_lang_auto_detect(gf->whisper_context, 0, 1, nullptr);
		language = whisper_lang_str(lang_id);
		obs_log(gf->log_level, "Detected language: %s", language.c_str());
	}

	if (whisper_full_result != 0) {
		obs_log(LOG_WARNING, "failed to process audio, error %d", whisper_full_result);
		return {DETECTION_RESULT_UNKNOWN, "", t0, t1, {}, ""};
	}

	float sentence_p = 0.0f;
	std::string text = "";
	std::string tokenIds = "";
	std::vector<whisper_token_data> tokens;
	for (int n_segment = 0; n_segment < whisper_full_n_segments(gf->whisper_context);
	     ++n_segment) {
		const int n_tokens = whisper_full_n_tokens(gf->whisper_context, n_segment);
		for (int j = 0; j < n_tokens; ++j) {
			// get token
			whisper_token_data token =
				whisper_full_get_token_data(gf->whisper_context, n_segment, j);
			const std::string token_str =
				whisper_token_to_str(gf->whisper_context, token.id);
			bool keep = true;
			// if the token starts with '[' and ends with ']', don't keep it
			if (token_str[0] == '[' && token_str[token_str.size() - 1] == ']') {
				keep = false;
			}
			// if this is a special token, don't keep it
			if (token.id >= 50256) {
				keep = false;
			}
			// if the second to last token is .id == 13 ('.'), don't keep it
			if (j == n_tokens - 2 && token.id == 13) {
				keep = false;
			}
			// token ids https://huggingface.co/openai/whisper-large-v3/raw/main/tokenizer.json
			if (token.id > 50365 && token.id <= 51865) {
				const float time = ((float)token.id - 50365.0f) * 0.02f;
				const float duration_s = (float)incoming_duration_ms / 1000.0f;
				const float ratio = time / duration_s;
				obs_log(gf->log_level,
					"Time token found %d -> %.3f. Duration: %.3f. Ratio: %.3f. Threshold %.2f",
					token.id, time, duration_s, ratio,
					gf->duration_filter_threshold);
				if (ratio > gf->duration_filter_threshold) {
					// ratio is too high, skip this detection
					obs_log(gf->log_level,
						"Time token ratio too high, skipping");
					return {DETECTION_RESULT_SILENCE, "", t0, t1, {}, language};
				}
				keep = false;
			}

			if (keep) {
				sentence_p += token.p;
				text += token_str;
				tokens.push_back(token);
			}
			obs_log(gf->log_level, "S %d, T %2d: %5d\t%s\tp: %.3f [keep: %d]",
				n_segment, j, token.id, token_str.c_str(), token.p, keep);
		}
	}
	sentence_p /= (float)tokens.size();
	if (sentence_p < gf->sentence_psum_accept_thresh) {
		obs_log(gf->log_level, "Sentence psum %.3f below threshold %.3f, skipping",
			sentence_p, gf->sentence_psum_accept_thresh);
		return {DETECTION_RESULT_SILENCE, "", t0, t1, {}, language};
	}

	obs_log(gf->log_level, "Decoded sentence: '%s'", text.c_str());

	if (gf->log_words) {
		obs_log(LOG_INFO, "[%s --> %s]%s(%.3f) %s", to_timestamp(t0).c_str(),
			to_timestamp(t1).c_str(), vad_state == VAD_STATE_PARTIAL ? "P" : " ",
			sentence_p, text.c_str());
	}

	if (text.empty() || text == "." || text == " " || text == "\n") {
		return {DETECTION_RESULT_SILENCE, "", t0, t1, {}, language};
	}

	return {vad_state == VAD_STATE_PARTIAL ? DETECTION_RESULT_PARTIAL : DETECTION_RESULT_SPEECH,
		text,
		t0,
		t1,
		tokens,
		language};
}

void run_inference_and_callbacks(transcription_filter_data *gf, uint64_t start_offset_ms,
				 uint64_t end_offset_ms, int vad_state)
{
	// get the data from the entire whisper buffer
	// add 50ms of silence to the beginning and end of the buffer
	const size_t pcm32f_size = gf->whisper_buffer.size / sizeof(float);
	const auto generation = gf->asr_batch_generation;
#ifdef ENABLE_TRANSCRIBE_CPP
	if (gf->transcribe_running.load() && vad_state == VAD_STATE_PARTIAL)
		return; // never re-send or translate tentative partials
#endif
	if (gf->clear_buffers.load() || generation != gf->caption_generation.load() || !pcm32f_size)
		return;
	const auto source_span = localvocal::ordered_duration(start_offset_ms, end_offset_ms);
	if (!source_span || *source_span == 0) {
		obs_log(LOG_WARNING, "ASR rejected inconsistent nonempty PCM timestamp range");
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		discard_audio_input_locked(gf);
		return;
	}
	const size_t pcm32f_size_with_silence = pcm32f_size + 2 * WHISPER_SAMPLE_RATE / 100;
	// allocate a new buffer and copy the data to it
	float *pcm32f_data = (float *)bzalloc(pcm32f_size_with_silence * sizeof(float));
	if (vad_state == VAD_STATE_PARTIAL) {
		// peek instead of pop, since this is a partial run that keeps the data in the buffer
		deque_peek_front(&gf->whisper_buffer, pcm32f_data + WHISPER_SAMPLE_RATE / 100,
				 pcm32f_size * sizeof(float));
	} else {
		deque_pop_front(&gf->whisper_buffer, pcm32f_data + WHISPER_SAMPLE_RATE / 100,
				pcm32f_size * sizeof(float));
	}

	auto inference_start_ts = now_ms();
	const auto audit_inference_start = std::chrono::steady_clock::now();

	struct DetectionResultWithText inference_result;
#ifdef ENABLE_TRANSCRIBE_CPP
	if (gf->transcribe_running.load()) {
		// Existing ASR worker, no Whisper/settings mutex held over loopback I/O.
		// Use original resampled PCM, not Whisper-specific silence padding.
		const auto text = localvocal::asr::request_transcription(gf,
			pcm32f_data + WHISPER_SAMPLE_RATE / 100, pcm32f_size, generation);
		if (!text || text->empty() || !gf->transcribe_running.load() ||
		    !gf->active.load() || gf->transcribe_muted.load() ||
		    gf->clear_buffers.load() || generation != gf->caption_generation.load()) {
			bfree(pcm32f_data);
			return;
		}
		inference_result = {DETECTION_RESULT_SPEECH, *text, start_offset_ms, end_offset_ms,
			{}, gf->transcribe_config.language};
	} else
#endif
		inference_result = run_whisper_inference(gf, pcm32f_data, pcm32f_size_with_silence,
			start_offset_ms, end_offset_ms, vad_state);
	// output inference result to a text source
	inference_result.audit_asr_inference_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - audit_inference_start).count();
	inference_result.audit_asr_source_span_ms = static_cast<int64_t>(*source_span);
	inference_result.audit_asr_audio_ms = static_cast<int64_t>(
		localvocal::frames_to_ns(pcm32f_size, WHISPER_SAMPLE_RATE) / localvocal::ns_per_ms);
	obs_log(LOG_INFO, "ASR stage: inference=%lld ms audio=%lld ms source_span=%llu ms final=%d",
		static_cast<long long>(inference_result.audit_asr_inference_ms),
		static_cast<long long>(inference_result.audit_asr_audio_ms),
		static_cast<unsigned long long>(*source_span), vad_state != VAD_STATE_PARTIAL);
	inference_result.translation_pause_epoch = gf->asr_batch_pause_epoch;
	set_text_callback(inference_start_ts, gf, inference_result, generation);

	if (gf->enable_audio_chunks_callback && vad_state != VAD_STATE_PARTIAL &&
	    generation == gf->caption_generation.load()) {
		audio_chunk_callback(gf, pcm32f_data, pcm32f_size_with_silence, vad_state,
				     inference_result);
	}

	// free the buffer
	bfree(pcm32f_data);
}

void whisper_loop(void *data)
{
	if (data == nullptr) {
		obs_log(LOG_ERROR, "whisper_loop: data is null");
		return;
	}

	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);

	obs_log(gf->log_level, "Starting whisper thread");

#ifdef LOCALVOCAL_MANAGED_ASR
	std::unique_ptr<localvocal::asr::ManagedProcess> managed;
	if (gf->transcribe_running.load() && gf->transcribe_managed_options.enabled) {
		managed = std::make_unique<localvocal::asr::ManagedProcess>();
		if (!managed->start(gf->transcribe_managed_options, [gf] { return !gf->transcribe_running.load(); })) {
			gf->transcribe_service_ready = false;
			gf->transcribe_running = false;
			return;
		}
		gf->transcribe_config.port = managed->port();
		gf->transcribe_config.model = managed->model();
		gf->transcribe_config.token = managed->token();
		if (!gf->transcribe_config.valid() || !gf->transcribe_running.load()) {
			gf->transcribe_service_ready = false;
			gf->transcribe_running = false;
			return;
		}
		// Drop any packet/generation boundary observed during startup.
		{
			std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
			discard_audio_input_locked(gf);
		}
		gf->transcribe_service_ready = true;
	}
#endif

	vad_state current_vad_state = {false, 0, 0, 0};
	uint64_t reported_discontinuities = 0;

	const char *whisper_loop_name = "Whisper loop";
	profile_register_root(whisper_loop_name, 50 * 1000 * 1000);

	// Thread main loop
	while (true) {
#ifdef LOCALVOCAL_MANAGED_ASR
		if (managed && !managed->alive()) {
			gf->transcribe_service_ready = false;
			gf->transcribe_running = false;
			obs_log(LOG_ERROR, "Managed transcribe.cpp service stopped; re-enable the filter to retry");
			break;
		}
#endif
		ProfileScope(whisper_loop_name);
		{
			ProfileScope("lock whisper ctx");
			std::lock_guard<std::mutex> lock(gf->whisper_ctx_mutex);
			ProfileScope("locked whisper ctx");
			if (gf->whisper_context == nullptr
#ifdef ENABLE_TRANSCRIBE_CPP
			    && !gf->transcribe_running.load()
#endif
			    ) {
				obs_log(LOG_WARNING, "ASR stopped, exiting thread");
				break;
			}
		}

		bool reset_audio = false, reset_context = false;
		{
			std::lock_guard<std::mutex> audio_lock(gf->whisper_buf_mutex);
			reset_audio = gf->clear_buffers.exchange(false);
			if (reset_audio) {
				reset_context = gf->audio_reset_clears_context;
				gf->audio_reset_clears_context = false;
			}
		}
		if (reset_audio) {
			deque_pop_front(&gf->resampled_buffer, nullptr, gf->resampled_buffer.size);
			deque_pop_front(&gf->whisper_buffer, nullptr, gf->whisper_buffer.size);
			current_vad_state = {false, 0, 0, 0};
			if (!reset_asr_resampler(gf)) {
				{
					std::lock_guard<std::mutex> audio_lock(gf->whisper_buf_mutex);
					gf->audio_reset_clears_context |= reset_context;
					gf->clear_buffers = true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
				continue;
			}
			if (reset_context)
				clear_current_caption(gf);
			else {
				// Pause-only PCM reset must not erase the retained cloud discourse.
				// Do not let recognized paused speech remain in the Whisper prompt.
				std::lock_guard<std::mutex> settings_lock(gf->settings_mutex);
				gf->last_transcription_sentence.clear();
			}
		}

		#ifdef ENABLE_TRANSCRIBE_CPP
		if (gf->transcribe_running.load() && (!gf->active.load() || gf->transcribe_muted.load())) {
			drain_cloud_captions(gf);
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			continue;
		}
		#endif
		if (gf->vad_mode == VAD_MODE_HYBRID) {
			current_vad_state = hybrid_vad_segmentation(gf, current_vad_state);
		} else if (gf->vad_mode == VAD_MODE_ACTIVE) {
			current_vad_state = vad_based_segmentation(gf, current_vad_state);
		} else if (gf->vad_mode == VAD_MODE_DISABLED) {
			current_vad_state = vad_disabled_segmentation(gf, current_vad_state);
		}

		if (!gf->cleared_last_sub) {
			// check if we should clear the current sub depending on the minimum subtitle duration
			uint64_t now = now_ms();
			if (localvocal::ordered_duration(gf->last_sub_render_time, now).value_or(0) > gf->max_sub_duration) {
				// clear the current sub, call the callback with an empty string
				obs_log(gf->log_level,
					"Clearing current subtitle. now: %lu ms, last: %lu ms", now,
					gf->last_sub_render_time);
				clear_current_caption(gf, false);
			}
		}

		const auto overflows = gf->audio_overflow_events.load();
		if (overflows != gf->reported_audio_overflows) {
			obs_log(LOG_WARNING,
				"ASR audio backlog exceeded 10 seconds; old audio dropped (%llu overload events)",
				static_cast<unsigned long long>(overflows));
			{
				std::lock_guard<std::mutex> lock(gf->cloud_mutex);
				localvocal::emit_caption_runtime_audit(gf->cloud_audit, "audio_backlog_drop",
					gf->audit_filter_instance, gf->caption_generation.load(),
					overflows - gf->reported_audio_overflows);
			}
			gf->reported_audio_overflows = overflows;
		}
		const auto discontinuities = gf->audio_discontinuities.load();
		if (discontinuities != reported_discontinuities) {
			obs_log(LOG_WARNING, "ASR source timestamp discontinuities=%llu; audio continuity reset",
				static_cast<unsigned long long>(discontinuities));
			{
				std::lock_guard<std::mutex> lock(gf->cloud_mutex);
				localvocal::emit_caption_runtime_audit(gf->cloud_audit, "audio_timestamp_discontinuity",
					gf->audit_filter_instance, gf->caption_generation.load(),
					discontinuities - reported_discontinuities);
			}
			reported_discontinuities = discontinuities;
		}
		drain_cloud_captions(gf);

		if (gf->input_cv.has_value())
			gf->input_cv->notify_one();

		// Sleep using the condition variable wshiper_thread_cv
		// This will wake up the thread if there is new data in the input buffer
		// or if the whisper context is null
		std::unique_lock<std::mutex> lock(gf->whisper_ctx_mutex);
		if (gf->input_buffers->size == 0) {
			gf->wshiper_thread_cv.wait_for(lock, std::chrono::milliseconds(250));
		}
	}

	#ifdef LOCALVOCAL_MANAGED_ASR
	if (managed) {
		gf->transcribe_service_ready = false;
		managed->stop();
		gf->transcribe_config.token.clear();
	}
#endif
	obs_log(gf->log_level, "Exiting whisper thread");
}
