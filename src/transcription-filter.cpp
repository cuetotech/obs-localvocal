#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/dstr.hpp>
#include <util/platform.h>

#include <algorithm>
#include <filesystem>
#include <cstdlib>
#include <mutex>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <bitset>
#include <regex>
#ifdef _WIN32
#define NOMINMAX
#include <Windows.h>
#endif

#include <QString>

#include "plugin-support.h"
#include "transcription-filter.h"
#include "transcription-filter-callbacks.h"
#include "transcription-filter-data.h"
#include "transcription-filter-utils.h"
#include "subtitle-overlay-policy.h"
#include "translation-hotkeys.h"
#include "transcription-utils.h"
#include "model-utils/model-downloader.h"
#include "whisper-utils/whisper-processing.h"
#include "whisper-utils/whisper-language.h"
#include "whisper-utils/whisper-model-utils.h"
#include "whisper-utils/whisper-utils.h"
#include "whisper-utils/whisper-params.h"
#ifdef LOCALVOCAL_NEMO_ASR
#include "asr/nemo-service.h"
#endif
#include "translation/language_codes.h"
#include "translation/cloud-translation/cloud-credentials.h"
#include "translation/cloud-translation/openai-request.h"
#include "translation/cloud-translation/chat-compatible-config.h"
#include "translation/translation-utils.h"
#include "translation/translation.h"
#include "translation/translation-includes.h"
#include "ui/filter-replace-dialog.h"
#include "ui/filter-replace-utils.h"

void set_source_signals(transcription_filter_data *gf, obs_source_t *parent_source)
{
	signal_handler_t *sh = obs_source_get_signal_handler(parent_source);
	signal_handler_connect(sh, "media_play", media_play_callback, gf);
	signal_handler_connect(sh, "media_started", media_started_callback, gf);
	signal_handler_connect(sh, "media_pause", media_pause_callback, gf);
	signal_handler_connect(sh, "media_restart", media_restart_callback, gf);
	signal_handler_connect(sh, "media_stopped", media_stopped_callback, gf);
	gf->source_signals_set = true;
}

void disconnect_source_signals(transcription_filter_data *gf, obs_source_t *parent_source)
{
	signal_handler_t *sh = obs_source_get_signal_handler(parent_source);
	signal_handler_disconnect(sh, "media_play", media_play_callback, gf);
	signal_handler_disconnect(sh, "media_started", media_started_callback, gf);
	signal_handler_disconnect(sh, "media_pause", media_pause_callback, gf);
	signal_handler_disconnect(sh, "media_restart", media_restart_callback, gf);
	signal_handler_disconnect(sh, "media_stopped", media_stopped_callback, gf);
	gf->source_signals_set = false;
}

void enumerate_gpu_devices(transcription_filter_data *gf)
{
#ifdef WHISPER_DYNAMIC_BACKENDS
	// Load CPU backends
	auto path = std::filesystem::path(obs_get_module_binary_path(obs_current_module()))
			    .parent_path();
#if !defined(_WIN32) && defined(__linux__)
	// Linux has modules in a subdirectory, Windows does not
	path /= "obs-localvocal";
#elif !defined(_WIN32)
	// MacOS is just weird
	path = path.parent_path() / "Frameworks";
#endif

	obs_log(LOG_INFO, "Loading dynamic backends from %s", path.string().c_str());
#ifdef _WIN32
	// CUDA dependency-directory preload: Windows LoadLibraryW does not search the
	// CUDA backend DLL's own directory for adjacent CUDA/cuBLAS dependencies.
	// Use LoadLibraryExW with an absolute path and per-DLL dependency search,
	// retaining this module until OBS exits so the GGML scan can reuse it.
	// No global PATH/SetDllDirectory changes or Windows driver install needed.
	static std::once_flag cuda_preload_once;
	static HMODULE cuda_preloaded = nullptr;
	std::call_once(cuda_preload_once, [&path] {
		std::error_code ec;
		const auto cuda_path = std::filesystem::absolute(path / "ggml-cuda.dll", ec);
		if (ec || !std::filesystem::is_regular_file(cuda_path, ec))
			return; // Non-NVIDIA packages legitimately omit CUDA.

		cuda_preloaded = LoadLibraryExW(cuda_path.wstring().c_str(), nullptr,
					      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
						      LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		if (!cuda_preloaded) {
			const DWORD error_code = GetLastError();
			obs_log(LOG_WARNING,
				"CUDA backend dependency-directory preload failed (Win32 %lu)",
				static_cast<unsigned long>(error_code));
		} else {
			obs_log(LOG_INFO,
				"CUDA backend dependency-directory preload succeeded; "
				"GGML registration still requires a positive backend score");
		}
	});
	// Diagnostic only: normal backend discovery remains unchanged unless
	// SOMANG_CUDA_DIAGNOSTICS=1 is set before OBS starts.
	const char *cuda_diagnostics = std::getenv("SOMANG_CUDA_DIAGNOSTICS");
	if (cuda_diagnostics && std::string(cuda_diagnostics) == "1") {
		static std::once_flag cuda_diagnostics_once;
		std::call_once(cuda_diagnostics_once, [&path] {
			const auto cuda_path = path / "ggml-cuda.dll";
			if (!std::filesystem::is_regular_file(cuda_path)) {
				obs_log(LOG_WARNING, "CUDA diagnostic: %s is missing",
					cuda_path.string().c_str());
				return;
			}
			obs_log(LOG_INFO, "CUDA diagnostic: explicitly loading %s",
				cuda_path.string().c_str());
			auto *cuda_backend = ggml_backend_load(cuda_path.string().c_str());
			if (cuda_backend) {
				obs_log(LOG_INFO, "CUDA diagnostic: registered %s with %zu devices",
					ggml_backend_reg_name(cuda_backend),
					ggml_backend_reg_dev_count(cuda_backend));
			} else {
				obs_log(LOG_WARNING,
					"CUDA diagnostic: explicit GGML backend load returned NULL; "
					"inspect preceding GGML loader messages");
			}
		});
	}
#endif
	// GGML's registry is process-wide and backend_load_all_from_path() is NOT
	// idempotent: calling it for each OBS filter appends duplicate devices.
	// Discover the backends once; each filter can independently enumerate the
	// same stable devices without registering extra CUDA/Vulkan entries.
	static std::once_flag backend_discovery_once;
	std::call_once(backend_discovery_once, [path] {
		ggml_backend_load_all_from_path(path.string().c_str());
	});
#endif

	// Enumerate backend devices to populate list
	auto backend_count = ggml_backend_dev_count();
	size_t gpu_count = 0;
	for (size_t i = 0; i < backend_count; i++) {
		auto backend_dev = ggml_backend_dev_get(i);
		auto name = ggml_backend_dev_name(backend_dev);
		auto desc = ggml_backend_dev_description(backend_dev);
		auto type = "UNKNOWN";
		bool add_device_to_config = false;
		switch (ggml_backend_dev_type(backend_dev)) {
		case GGML_BACKEND_DEVICE_TYPE_CPU:
			type = "CPU";
			break;
		case GGML_BACKEND_DEVICE_TYPE_GPU:
			type = "GPU";
			add_device_to_config = true;
			break;
		case GGML_BACKEND_DEVICE_TYPE_ACCEL:
			type = "ACCEL";
			break;
		case GGML_BACKEND_DEVICE_TYPE_IGPU:
			type = "IGPU";
			add_device_to_config = true;
			break;
		};
		if (add_device_to_config) {
			gpu_device_info device;
			device.device_index = i;
			device.device_name = name;
			device.device_description = desc;
			gf->gpu_devices.push_back(device);
			gpu_count++;
		}
		obs_log(LOG_INFO, "Backend device %d (%s): %s - %s", i, type, name, desc);
	};
}

struct obs_audio_data *transcription_filter_filter_audio(void *data, struct obs_audio_data *audio)
{
	if (!audio) {
		return nullptr;
	}

	if (data == nullptr) {
		return audio;
	}

	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);

	// Lazy initialization of source signals
	if (!gf->source_signals_set) {
		// obs_filter_get_parent only works in the filter function
		obs_source_t *parent_source = obs_filter_get_parent(gf->context);
		if (parent_source != nullptr) {
			set_source_signals(gf, parent_source);
		}
	}

	if (!gf->active) {
#ifdef LOCALVOCAL_NEMO_ASR
		if (gf->nemo_selected.load()) gf->nemo_input_gap = true;
#endif
		return audio;
	}

#ifdef LOCALVOCAL_NEMO_ASR
	if (gf->nemo_selected.load()) {
		auto *parent = obs_filter_get_parent(gf->context);
		const bool muted = !gf->process_while_muted && parent && obs_source_muted(parent);
		if (!gf->nemo_muted.exchange(muted) && muted)
			gf->nemo_input_gap = true;
		if (muted || !gf->nemo_accept_audio.load())
			return audio;
	} else
#endif
	if (gf->whisper_context == nullptr
#ifdef ENABLE_TRANSCRIBE_CPP
	    && !gf->transcribe_running.load()
#endif
	    ) {
		// No ASR backend initialized, just pass through
		return audio;
	}

	// Check if process while muted is not enabled (e.g. the user wants to avoid processing audio
	// when the source is muted)
	if (!gf->process_while_muted) {
		// Check if the parent source is muted
		obs_source_t *parent_source = obs_filter_get_parent(gf->context);
		if (parent_source != nullptr && obs_source_muted(parent_source)) {
			// Drop in-flight alternate ASR and buffered input at the mute transition.
#ifdef ENABLE_TRANSCRIBE_CPP
			if (gf->transcribe_running.load() && !gf->transcribe_muted.exchange(true)) {
				std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
				discard_audio_input_locked(gf);
			}
#endif
			return audio;
		}
	}

	{
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex); // scoped lock
#ifdef LOCALVOCAL_NEMO_ASR
		if (gf->nemo_selected.load()) {
			if (!gf->nemo_accept_audio.load() || gf->nemo_muted.load())
				return audio;
		} else
#endif
		{
#ifdef ENABLE_TRANSCRIBE_CPP
			if (gf->transcribe_running.load() && gf->transcribe_muted.exchange(false))
				discard_audio_input_locked(gf);
			if (!gf->transcribe_running.load() && gf->whisper_context == nullptr)
				return audio;
#ifdef LOCALVOCAL_MANAGED_ASR
			if (gf->transcribe_running.load() && !gf->transcribe_service_ready.load())
				return audio; // No queued microphone audio while a managed service starts.
#endif
#else
			if (gf->whisper_context == nullptr)
				return audio;
#endif
		}
		if (!audio->frames || !gf->sample_rate || audio->frames > gf->frames)
			return audio;
		const auto pause_epoch = localvocal_translation_epoch();
		if (gf->audio_pause_epoch != pause_epoch) {
			// The first packet in a new pause epoch can never share an ASR
			// segment with packets from the prior epoch.
			if (gf->cloud_audio_epoch_enabled.load())
				discard_audio_input_locked(gf, false, false);
			gf->audio_pause_epoch = pause_epoch;
		}
		const auto packet = gf->audio_packet_clock.observe(audio->timestamp,
			localvocal::steady_now_ns(), audio->frames, gf->sample_rate);
		if (packet.discontinuity) {
			// No speech segment may combine samples across a source timestamp jump.
			for (size_t c = 0; c < gf->channels; ++c)
				deque_pop_front(&gf->input_buffers[c], nullptr, gf->input_buffers[c].size);
			deque_pop_front(&gf->info_buffer, nullptr, gf->info_buffer.size);
			++gf->audio_discontinuities;
			++gf->caption_generation;
			gf->audio_reset_clears_context = true;
			gf->clear_buffers = true;
		}
		// push back current audio data to input deque
		for (size_t c = 0; c < gf->channels; c++) {
			deque_push_back(&gf->input_buffers[c], audio->data[c],
					audio->frames * sizeof(float));
		}
		// push audio packet info (timestamp/frame count) to info deque
		struct transcription_filter_audio_info info = {0};
		info.frames = audio->frames; // number of frames in this packet
		// calculate timestamp offset from the start of the stream
		info.timestamp_offset_ns = packet.span.start;
		deque_push_back(&gf->info_buffer, &info, sizeof(info));
		// Keep the live audio path bounded; trim complete packets and their paired metadata.
		// Never wait for Google or caption dwell in this callback. Report gaps on the ASR thread.
		bool bounded = gf->sermon_mode;
		size_t backlog_seconds = 10;
#ifdef ENABLE_TRANSCRIBE_CPP
		bounded = bounded || gf->transcribe_running.load();
#endif
#ifdef LOCALVOCAL_NEMO_ASR
		if (gf->nemo_selected.load()) {
			bounded = true;
			backlog_seconds = 2;
		}
#endif
		if (bounded) {
			const size_t limit =
				static_cast<size_t>(gf->sample_rate) * backlog_seconds * sizeof(float);
			bool dropped = false;
			while (gf->input_buffers[0].size > limit &&
			       gf->info_buffer.size >= sizeof(transcription_filter_audio_info)) {
				transcription_filter_audio_info old_info{};
				deque_pop_front(&gf->info_buffer, &old_info, sizeof(old_info));
				for (size_t c = 0; c < gf->channels; ++c)
					deque_pop_front(&gf->input_buffers[c], nullptr,
							old_info.frames * sizeof(float));
				dropped = true;
			}
			if (dropped) {
				++gf->audio_overflow_events;
				++gf->caption_generation;
				gf->audio_reset_clears_context = true;
				gf->clear_buffers = true;
			}
		}
		gf->wshiper_thread_cv.notify_one();
	}

	return audio;
}

const char *transcription_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return MT_("transcription_filterAudioFilter");
}

void transcription_filter_remove(void *data, obs_source_t *source)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);

	obs_log(gf->log_level, "filter remove");

	disconnect_source_signals(gf, source);
}

#ifdef ENABLE_WEBVTT

void remove_all_webvtt_outputs(std::unique_lock<std::mutex> &active_outputs_lock,
			       transcription_filter_data &gf);
#endif

void transcription_filter_destroy(void *data)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);

	if (gf->context) {
		auto sh_filter = obs_source_get_signal_handler(gf->context);
		if (sh_filter)
			signal_handler_disconnect(sh_filter, "enable", enable_callback, gf);
	}
	if (gf->recording_callback_registered)
		obs_frontend_remove_event_callback(recording_state_callback, gf);

	localvocal_translation_filter_unregister(gf);
	obs_log(gf->log_level, "filter destroy");
	gf->model_callbacks->close();
	gf->active = false;
	gf->cloud_pipeline.stop();
	if (gf->native_pipeline)
		gf->native_pipeline->stop();
	shutdown_whisper_thread(gf);

	if (gf->resampler_to_whisper) {
		audio_resampler_destroy(gf->resampler_to_whisper);
	}

	{
		std::lock_guard<std::mutex> lockbuf(gf->whisper_buf_mutex);
		bfree(gf->copy_buffers[0]);
		gf->copy_buffers[0] = nullptr;
		for (size_t i = 0; i < gf->channels; i++) {
			deque_free(&gf->input_buffers[i]);
		}
	}
	deque_free(&gf->info_buffer);

	deque_free(&gf->resampled_buffer);
	deque_free(&gf->whisper_buffer);

#ifdef ENABLE_WEBVTT
	{
		auto lock = std::unique_lock(gf->active_outputs_mutex);
		remove_all_webvtt_outputs(lock, *gf);
		gf->active_outputs.clear();
	}
#endif

	if (gf->captions_monitor.isEnabled()) {
		gf->captions_monitor.stopThread();
	}
	if (gf->translation_monitor.isEnabled()) {
		gf->translation_monitor.stopThread();
	}
	if (gf->cloud_translation_monitor.isEnabled()) {
		gf->cloud_translation_monitor.stopThread();
	}

	gf->~transcription_filter_data();
	bfree(gf);
}

void text_output_source_update(const char *new_text_source_name, std::string &text_source,
			       transcription_filter_data *gf)
{
	if (new_text_source_name == nullptr || strcmp(new_text_source_name, "none") == 0 ||
	    strcmp(new_text_source_name, "(null)") == 0 || strlen(new_text_source_name) == 0) {
		// new selected text source is not valid, release the old one
		send_caption_to_source(text_source, "", gf);
		text_source.clear();
	} else {
		if (text_source != new_text_source_name) {
			obs_log(gf->log_level, "Clearing previous text source %s",
				text_source.c_str());
			send_caption_to_source(text_source, "", gf);
		}
		text_source = new_text_source_name;
	}
}

void transcription_filter_update(void *data, obs_data_t *s)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);
	std::unique_lock<std::mutex> settings_lock(gf->settings_mutex);
#ifdef LOCALVOCAL_NEMO_ASR
	if (gf->nemo_selected.load()) {
		gf->nemo_accept_audio = false;
		gf->nemo_running = false;
	}
#endif
	++gf->caption_generation;
	if (gf->native_pipeline)
		gf->native_pipeline->reset();
	obs_log(gf->log_level, "LocalVocal filter update");

	gf->log_level = (int)obs_data_get_int(s, "log_level");
	gf->vad_mode = (int)obs_data_get_int(s, "vad_mode");
	gf->log_words = obs_data_get_bool(s, "log_words");
	gf->caption_to_stream = obs_data_get_bool(s, "caption_to_stream");
#ifdef ENABLE_WEBVTT
	gf->webvtt_caption_to_stream = obs_data_get_bool(s, "webvtt_caption_to_stream");
	gf->webvtt_caption_to_recording = obs_data_get_bool(s, "webvtt_caption_to_recording");

	{
		auto lock = std::unique_lock(gf->webvtt_settings_mutex);
		gf->latency_to_video_in_msecs = static_cast<uint16_t>(std::max(
			0ll, std::min(static_cast<long long>(std::numeric_limits<uint16_t>::max()),
				      obs_data_get_int(s, "webvtt_latency_to_video_in_msecs"))));
		gf->send_frequency_hz = static_cast<uint8_t>(std::max(
			1ll, std::min(static_cast<long long>(std::numeric_limits<uint8_t>::max()),
				      obs_data_get_int(s, "webvtt_send_frequency_hz"))));

		gf->active_languages.clear();
		DStr name_buffer;
		for (size_t i = 0; i < MAX_WEBVTT_TRACKS; i++) {
			dstr_printf(name_buffer, "webvtt_language_%zu", i);
			if (!obs_data_has_user_value(s, name_buffer->array))
				continue;

			std::string lang = obs_data_get_string(s, name_buffer->array);
			if (lang.empty())
				continue;

			if (std::find(gf->active_languages.begin(), gf->active_languages.end(),
				      lang) != gf->active_languages.end()) {
				obs_log(LOG_WARNING, "Not adding duplicate language '%s'",
					lang.c_str());
				continue;
			}

			gf->active_languages.push_back(lang);
		}
	}
#endif
	gf->save_to_file = obs_data_get_bool(s, "file_output_enable");
	gf->save_srt = obs_data_get_bool(s, "subtitle_save_srt");
	gf->truncate_output_file = obs_data_get_bool(s, "truncate_output_file");
	gf->save_only_while_recording = obs_data_get_bool(s, "only_while_recording");
	gf->rename_file_to_match_recording = obs_data_get_bool(s, "rename_file_to_match_recording");
	// Reset the source-relative timestamp origin and matching queued PCM together.
	{
		std::lock_guard<std::mutex> audio_lock(gf->whisper_buf_mutex);
		gf->start_timestamp_ms = now_ms();
		discard_audio_input_locked(gf, true);
	}
	gf->sentence_number = 1;
	gf->process_while_muted = obs_data_get_bool(s, "process_while_muted");
	gf->min_sub_duration = (int)obs_data_get_int(s, "min_sub_duration");
	gf->max_sub_duration = (int)obs_data_get_int(s, "max_sub_duration");
	gf->last_sub_render_time = now_ms();
	gf->duration_filter_threshold = (float)obs_data_get_double(s, "duration_filter_threshold");
	gf->segment_duration = (int)obs_data_get_int(s, "segment_duration");
	gf->partial_transcription = obs_data_get_bool(s, "partial_group");
#ifdef ENABLE_TRANSCRIBE_CPP
	if (std::string(obs_data_get_string(s, "asr_backend")) == "transcribe_cpp")
		gf->partial_transcription = false; // Only finalized VAD segments, not re-decodes.
#endif
	gf->partial_latency = (int)obs_data_get_int(s, "partial_latency");
	bool new_buffered_output = obs_data_get_bool(s, "buffered_output") &&
				   !obs_data_get_bool(s, "sermon_mode");
	int new_buffer_num_lines = (int)obs_data_get_int(s, "buffer_num_lines");
	int new_buffer_num_chars_per_line = (int)obs_data_get_int(s, "buffer_num_chars_per_line");
	TokenBufferSegmentation new_buffer_output_type =
		(TokenBufferSegmentation)obs_data_get_int(s, "buffer_output_type");
	const char *filter_words_replace = obs_data_get_string(s, "filter_words_replace");
	if (filter_words_replace != nullptr && strlen(filter_words_replace) > 0) {
		obs_log(gf->log_level, "filter_words_replace: %s", filter_words_replace);
		// deserialize the filter words replace
		try {
			gf->filter_words_replace =
				deserialize_filter_words_replace(filter_words_replace);
		} catch (const std::exception &e) {
			obs_log(LOG_ERROR, "Error deserialising filter words: %s", e.what());
		}
	} else {
		// clear the filter words replace
		gf->filter_words_replace.clear();
	}

	if (gf->save_to_file) {
		gf->output_file_path = "";
		// set the output file path
		const char *output_file_path = obs_data_get_string(s, "subtitle_output_filename");
		if (output_file_path != nullptr && strlen(output_file_path) > 0) {
			gf->output_file_path = output_file_path;
		} else {
			obs_log(gf->log_level, "output file path is empty, but selected to save");
		}
	}

	if (new_buffered_output) {
		obs_log(gf->log_level, "buffered_output enable");
		if (!gf->buffered_output || !gf->captions_monitor.isEnabled()) {
			obs_log(gf->log_level, "buffered_output currently disabled, enabling");
			gf->buffered_output = true;
			gf->captions_monitor.initialize(
				gf,
				[gf](const std::string &text) {
					if (gf->buffered_output) {
						send_caption_to_source(gf->text_source_name, text,
								       gf);
					}
				},
				new_buffer_num_lines, new_buffer_num_chars_per_line,
				std::chrono::seconds(3), new_buffer_output_type);
			gf->translation_monitor.initialize(
				gf,
				[gf](const std::string &translated_text) {
					if (gf->buffered_output) {
						send_caption_to_source(
							(gf->translation_output.empty() ||
							 (gf->translation_output == "none"))
								? gf->text_source_name
								: gf->translation_output,
							translated_text, gf);
					}
				},
				new_buffer_num_lines, new_buffer_num_chars_per_line,
				std::chrono::seconds(3), new_buffer_output_type);
			gf->cloud_translation_monitor.initialize(
				gf,
				[gf](const std::string &translated_text) {
					if (gf->buffered_output) {
						send_caption_to_source(
							gf->translate_cloud_output,
							translated_text, gf);
					}
				},
				new_buffer_num_lines, new_buffer_num_chars_per_line,
				std::chrono::seconds(3), new_buffer_output_type);
		} else {
			if (new_buffer_num_lines != gf->buffered_output_num_lines ||
			    new_buffer_num_chars_per_line != gf->buffered_output_num_chars ||
			    new_buffer_output_type != gf->buffered_output_output_type) {
				obs_log(gf->log_level,
					"buffered_output parameters changed, updating");
				gf->captions_monitor.clear();
				gf->captions_monitor.setNumSentences(new_buffer_num_lines);
				gf->captions_monitor.setNumPerSentence(
					new_buffer_num_chars_per_line);
				gf->captions_monitor.setSegmentation(new_buffer_output_type);
				gf->captions_monitor.setCaptionPresentationCallback(
					[gf](const std::string &text) {
						if (gf->buffered_output) {
							send_caption_to_source(gf->text_source_name,
									       text, gf);
						}
					});

				gf->translation_monitor.clear();
				gf->translation_monitor.setNumSentences(new_buffer_num_lines);
				gf->translation_monitor.setNumPerSentence(
					new_buffer_num_chars_per_line);
				gf->translation_monitor.setSegmentation(new_buffer_output_type);
				gf->translation_monitor.setCaptionPresentationCallback(
					[gf](const std::string &translated_text) {
						if (gf->buffered_output) {
							send_caption_to_source(
								(gf->translation_output.empty() ||
								 (gf->translation_output == "none"))
									? gf->text_source_name
									: gf->translation_output,
								translated_text, gf);
						}
					});

				gf->cloud_translation_monitor.clear();
				gf->cloud_translation_monitor.setNumSentences(new_buffer_num_lines);
				gf->cloud_translation_monitor.setNumPerSentence(
					new_buffer_num_chars_per_line);
				gf->cloud_translation_monitor.setSegmentation(
					new_buffer_output_type);
				gf->cloud_translation_monitor.setCaptionPresentationCallback(
					[gf](const std::string &translated_text) {
						if (gf->buffered_output) {
							send_caption_to_source(
								gf->translate_cloud_output,
								translated_text, gf);
						}
					});
			}
		}
		gf->buffered_output_num_lines = new_buffer_num_lines;
		gf->buffered_output_num_chars = new_buffer_num_chars_per_line;
		gf->buffered_output_output_type = new_buffer_output_type;
	} else {
		obs_log(gf->log_level, "buffered_output disable");
		if (gf->buffered_output) {
			obs_log(gf->log_level, "buffered_output currently enabled, disabling");
			if (gf->captions_monitor.isEnabled()) {
				gf->captions_monitor.clear();
				gf->captions_monitor.stopThread();
				gf->translation_monitor.clear();
				gf->translation_monitor.stopThread();
				gf->cloud_translation_monitor.clear();
				gf->cloud_translation_monitor.stopThread();
			}
			gf->buffered_output = false;
		}
	}

	bool new_translate = obs_data_get_bool(s, "translate");
	gf->target_lang = obs_data_get_string(s, "translate_target_language");
	gf->native_config.context_sentences = static_cast<int>(
		std::clamp<long long>(obs_data_get_int(s, "translate_add_context"), 0, 5));
	gf->native_config.style = (InputTokenizationStyle)obs_data_get_int(s, "translate_input_tokenization_style");
	gf->native_config.placement.device = static_cast<localvocal::NativeDevice>(obs_data_get_int(s, "translation_device"));
	gf->native_config.placement.cuda_index = static_cast<int>(obs_data_get_int(s, "translation_cuda_index"));
	gf->native_config.placement.cpu_threads = static_cast<int>(obs_data_get_int(s, "translation_cpu_threads"));
	gf->translate_only_full_sentences = obs_data_get_bool(s, "translate_only_full_sentences");
	text_output_source_update(obs_data_get_string(s, "translate_output"),
				  gf->translation_output, gf);
	std::string new_translate_model_index = obs_data_get_string(s, "translate_model");
	std::string new_translation_model_path_external =
		obs_data_get_string(s, "translation_model_path_external");

	// Capture decoding settings before a catalog model is loaded asynchronously.
	ctranslate2::TranslationOptions translation_options;
	translation_options.sampling_temperature =
		(float)obs_data_get_double(s, "translation_sampling_temperature");
	translation_options.repetition_penalty =
		(float)obs_data_get_double(s, "translation_repetition_penalty");
	translation_options.beam_size = (int)obs_data_get_int(s, "translation_beam_size");
	translation_options.max_decoding_length =
		(int)obs_data_get_int(s, "translation_max_decoding_length");
	translation_options.no_repeat_ngram_size =
		(int)obs_data_get_int(s, "translation_no_repeat_ngram_size");
	translation_options.max_input_length =
		(int)obs_data_get_int(s, "translation_max_input_length");

	gf->native_config.options = translation_options;
	if (new_translate) {
		if (new_translate != gf->translate ||
		    new_translate_model_index != gf->translation_model_index ||
		    new_translation_model_path_external != gf->translation_model_path_external) {
			// translation settings changed
			gf->translation_model_index = new_translate_model_index;
			gf->translation_model_path_external = new_translation_model_path_external;
			if (gf->translation_model_index != "whisper-based-translation") {
				start_translation(gf, translation_options);
			} else {
				gf->model_callbacks->cancel(1);
				// whisper-based translation
				obs_log(gf->log_level, "Starting whisper-based translation...");
				gf->translate = false;
			}
		}
	} else {
		gf->model_callbacks->cancel(1);
		gf->translate = false;
	}

	if (!gf->translate)
		gf->native_config.model_path.clear();

	// One-time migration of the old shared cloud key to the provider that
	// actually owned it. Keep legacy key for older plugin builds/other providers.
	// Do not re-migrate when the user later changes providers.
	if (!obs_data_get_bool(s, "translate_cloud_credentials_migrated")) {
		const std::string old_provider = obs_data_get_string(s, "translate_cloud_provider");
		const std::string old_key = obs_data_get_string(s, "translate_cloud_api_key");
		const char *key_setting = localvocal::dedicated_cloud_key_setting(old_provider);
		if (key_setting && !obs_data_has_user_value(s, key_setting) && !old_key.empty())
			obs_data_set_string(s, key_setting, old_key.c_str());
		obs_data_set_bool(s, "translate_cloud_credentials_migrated", true);
	}

	{
		std::lock_guard<std::mutex> cloud_lock(gf->cloud_mutex);
		gf->cloud_pipeline.reset();
		gf->cloud_audit.reset();
		if (obs_data_get_bool(s, "cloud_audit_enabled"))
			gf->cloud_audit = localvocal::acquire_caption_audit(static_cast<unsigned>(
				std::clamp<long long>(obs_data_get_int(s, "cloud_audit_retention_days"), 1, 90)));
		gf->openai_speech_context.clear();
		gf->openai_context_source_language.clear();
		gf->pause_context_window.invalidate();
		gf->sermon_mode = obs_data_get_bool(s, "sermon_mode");
		gf->cloud_caption_options.readable = gf->sermon_mode;
		gf->cloud_caption_options.adaptive_grouping =
			obs_data_get_bool(s, "english_adaptive_grouping");
		gf->cloud_caption_options.line_chars = static_cast<size_t>(
			std::clamp<long long>(obs_data_get_int(s, "english_line_chars"), 24, 60));
		gf->cloud_caption_options.chars_per_second = static_cast<unsigned>(
			std::clamp<long long>(obs_data_get_int(s, "english_reading_cps"), 10, 25));
		gf->cloud_caption_options.min_dwell = std::chrono::milliseconds(
			std::clamp<long long>(obs_data_get_int(s, "english_min_dwell"), 1000,
					      6000));
		gf->cloud_caption_options.max_dwell = std::chrono::milliseconds(
			std::clamp<long long>(obs_data_get_int(s, "english_max_dwell"),
					      gf->cloud_caption_options.min_dwell.count(), 10000));
		gf->cloud_caption_options.max_age = std::chrono::milliseconds(
			std::clamp<long long>(obs_data_get_int(s, "english_max_age"), 6000, 30000));
		gf->cloud_pipeline.configure(gf->cloud_caption_options);
		if (gf->native_pipeline) {
			const auto config = gf->native_config;
			const auto engine = gf->native_engine;
			const bool enabled = gf->translate;
			gf->native_pipeline->configure(gf->cloud_caption_options, [engine, config, enabled] {
				if (enabled)
					engine->prepare(config);
				else
					engine->release();
			});
		}
		obs_log(LOG_INFO, "Cloud caption configuration: filter=%llu readable=%d adaptive_grouping=%d line_chars=%zu cps=%zu min_dwell_ms=%lld max_dwell_ms=%lld max_age_ms=%lld",
			static_cast<unsigned long long>(gf->audit_filter_instance),
			static_cast<int>(gf->cloud_caption_options.readable),
			static_cast<int>(gf->cloud_caption_options.adaptive_grouping),
			static_cast<size_t>(gf->cloud_caption_options.line_chars),
			static_cast<size_t>(gf->cloud_caption_options.chars_per_second),
			static_cast<long long>(gf->cloud_caption_options.min_dwell.count()),
			static_cast<long long>(gf->cloud_caption_options.max_dwell.count()),
			static_cast<long long>(gf->cloud_caption_options.max_age.count()));
		gf->translate_cloud = obs_data_get_bool(s, "translate_cloud");
		gf->cloud_audio_epoch_enabled.store(gf->translate_cloud);
		// Also handle Cloud Translation being enabled after filter creation.
		// Keep General transcription routing untouched.
		if (localvocal::should_default_cloud_to_english(
			    gf->translate_cloud, obs_data_get_string(s, "translate_cloud_output"),
			    obs_data_get_string(s, "subtitle_sources"))) {
			obs_data_set_string(s, "translate_cloud_output",
					    localvocal::kEnglishSubtitlesSource);
			obs_log(LOG_INFO, "Cloud destination set to English Subtitles; General output unchanged");
		}
		gf->translate_cloud_config.provider =
			obs_data_get_string(s, "translate_cloud_provider");
		gf->translate_cloud_config.model =
			obs_data_get_string(s, "translate_cloud_openai_model");
		gf->openai_context_sentences = static_cast<int>(std::clamp<long long>(
			obs_data_get_int(s, "translate_cloud_openai_context"), 0, 3));
		gf->translate_cloud_config.openai_sermon_context_card =
			localvocal::bounded_sermon_context_card(
				obs_data_get_string(s, "translate_cloud_openai_sermon_context_card"));
		gf->translate_cloud_config.openai_store_response =
			obs_data_get_bool(s, "translate_cloud_openai_store_response");
		gf->translate_cloud_config.openai_reasoning_effort =
			obs_data_get_string(s, "translate_cloud_openai_reasoning_effort");
		gf->translate_cloud_config.openai_session_limit_usd =
			std::clamp(obs_data_get_double(s, "translate_cloud_openai_budget_usd"),
				   0.0, 40.0);
		gf->translate_cloud_config.openai_usage = gf->openai_usage;
		gf->translate_cloud_target_language =
			obs_data_get_string(s, "translate_cloud_target_language");
		text_output_source_update(obs_data_get_string(s, "translate_cloud_output"),
					  gf->translate_cloud_output, gf);
		gf->translate_cloud_only_full_sentences =
			obs_data_get_bool(s, "translate_cloud_only_full_sentences");
		gf->translate_cloud_config.access_key = localvocal::selected_cloud_api_key(
			gf->translate_cloud_config.provider,
			obs_data_get_string(s, "translate_cloud_google_api_key"),
			obs_data_get_string(s, "translate_cloud_openai_api_key"),
			obs_data_get_string(s, "translate_cloud_api_key"));
		gf->translate_cloud_config.secret_key =
			obs_data_get_string(s, "translate_cloud_secret_key");
		gf->translate_cloud_config.free =
			obs_data_get_bool(s, "translate_cloud_deepl_free");
		gf->translate_cloud_config.region =
			obs_data_get_string(s, "translate_cloud_region");
		gf->translate_cloud_config.endpoint =
			obs_data_get_string(s, "translate_cloud_endpoint");
		gf->translate_cloud_config.body = obs_data_get_string(s, "translate_cloud_body");
		gf->translate_cloud_config.response_json_path =
			obs_data_get_string(s, "translate_cloud_response_json_path");
		if (gf->translate_cloud_config.provider == "compatible") {
			auto &config = gf->translate_cloud_config;
			// Never use the legacy, Google or OpenAI key/model on this path.
			config.access_key.clear();
			config.endpoint.clear();
			config.model.clear();
			config.chat_reasoning_effort.clear();
			config.chat_token_field.clear();
			config.chat_token_limit = 0;
			config.chat_profile_id.clear();
			config.openai_usage.reset();
			config.openai_store_response = false;
			config.openai_session_limit_usd = 0.0;
			config.openai_reasoning_effort = "auto";
			gf->openai_context_sentences = static_cast<int>(std::clamp<long long>(
				obs_data_get_int(s, "translate_cloud_chat_context"), 0, 3));
			config.openai_sermon_context_card = localvocal::bounded_sermon_context_card(
				obs_data_get_string(s, "translate_cloud_chat_sermon_card"));
			const auto catalog = localvocal::read_chat_catalog();
			const auto *profile = localvocal::find_chat_profile(
				catalog, obs_data_get_string(s, "translate_cloud_chat_profile"));
			if (profile) {
				const auto *model = localvocal::find_chat_model(*profile, s);
				if (model) {
					config.endpoint = profile->endpoint;
					config.chat_profile_id = profile->id;
					config.model = model->id;
					config.access_key = obs_data_get_string(
						s, localvocal::chat_key_setting(*profile).c_str());
					config.chat_reasoning_effort = model->reasoning;
					config.chat_token_field = model->token_field;
					config.chat_token_limit = model->token_limit;
				}
			}
			if (config.model.empty())
				obs_log(LOG_WARNING, "Compatible profile/model invalid; no fallback provider selected");
		}
	}

	int new_backend_device = (int)obs_data_get_int(s, "backend_device");
	bool enable_flash_attn = obs_data_get_bool(s, "enable_flash_attn");
	bool whisper_backend_changed = localvocal::backend_requires_reload(
		gf->gpu_device, new_backend_device, gf->enable_flash_attn, enable_flash_attn);
	gf->gpu_device = new_backend_device;
	gf->enable_flash_attn = enable_flash_attn;

	obs_log(gf->log_level, "update text source");
	// update the text source
	text_output_source_update(obs_data_get_string(s, "subtitle_sources"), gf->text_source_name,
				  gf);

	obs_log(gf->log_level, "update whisper params");
	{
		std::lock_guard<std::mutex> lock(gf->whisper_ctx_mutex);

		gf->n_context_sentences = (int)obs_data_get_int(s, "n_context_sentences");

		gf->sentence_psum_accept_thresh =
			(float)obs_data_get_double(s, "sentence_psum_accept_thresh");

		apply_whisper_params_from_settings(gf->whisper_params, s);

		// if (gf->whisper_params.abort_callback == nullptr) {
		// 	gf->whisper_params.abort_callback = whisper_abort_callback;
		// }

		if (!new_translate || gf->translation_model_index != "whisper-based-translation") {
			const char *whisper_language_select =
				obs_data_get_string(s, "whisper_language_select");
			const bool language_selected = whisper_language_select != nullptr &&
						       strlen(whisper_language_select) > 0;
			gf->whisper_params.language = (language_selected) ? whisper_language_select
									  : "auto";
			gf->whisper_params.detect_language = !language_selected;
		} else {
			// take the language from gf->target_lang
			if (language_codes_to_whisper.count(gf->target_lang) > 0) {
				gf->whisper_params.language =
					language_codes_to_whisper[gf->target_lang].c_str();
				gf->whisper_params.detect_language = false;
			} else {
				gf->whisper_params.language = "auto";
				gf->whisper_params.detect_language = true;
			}
		}

		if (gf->vad) {
			const float vad_threshold = (float)obs_data_get_double(s, "vad_threshold");
			gf->vad->set_threshold(vad_threshold);
		}
	}

	// Reload joins the inference thread, whose callback also uses settings_mutex.
	settings_lock.unlock();
#ifdef LOCALVOCAL_NEMO_ASR
	const bool select_nemo = localvocal::asr::backend_from_setting(
		obs_data_get_string(s, "asr_backend")) == localvocal::asr::Backend::Nemo;
	if (select_nemo) {
		const bool switching = !gf->nemo_selected.exchange(true);
		gf->nemo_accept_audio = false;
		gf->model_callbacks->cancel(0);
		shutdown_whisper_thread(gf);
		localvocal::asr::clear_nemo_input(gf);
		if (switching) {
			gf->nemo_muted = false;
			gf->vad.reset();
			gf->whisper_model_file_currently_loaded.clear();
			clear_current_caption(gf);
		}
		if (gf->context && (obs_source_enabled(gf->context) || gf->initial_creation)) {
			if (gf->initial_creation) gf->active = true;
			gf->initial_creation = false;
			localvocal::asr::start_nemo_service(gf, s);
		}
		return;
	}
	if (gf->nemo_selected.load()) {
		shutdown_whisper_thread(gf);
		localvocal::asr::clear_nemo_input(gf);
		gf->whisper_model_file_currently_loaded.clear();
		clear_current_caption(gf);
		gf->nemo_selected = false;
	}
#endif
	if (gf->context != nullptr && (obs_source_enabled(gf->context) || gf->initial_creation)) {
		#ifdef ENABLE_TRANSCRIBE_CPP
		const std::string asr_backend = obs_data_get_string(s, "asr_backend");
		if (asr_backend == "transcribe_cpp" || gf->transcribe_running.load() ||
		    (!asr_backend.empty() && asr_backend != "whisper")) {
			update_whisper_model(gf);
			if (gf->initial_creation) {
				gf->active = true;
				gf->initial_creation = false;
			}
			return;
		}
		#endif
		if (gf->initial_creation) {
			obs_log(LOG_INFO, "Initial filter creation and source enabled");

			// source was enabled on creation
			update_whisper_model(gf);
			gf->active = true;
			gf->initial_creation = false;
		} else {
			// check if the whisper model selection or backend device has changed
			const std::string new_model_path =
				obs_data_get_string(s, "whisper_model_path") != nullptr
					? obs_data_get_string(s, "whisper_model_path")
					: "Whisper Tiny English (74Mb)";
			if (gf->whisper_model_path != new_model_path) {
				obs_log(LOG_INFO, "New model selected: %s", new_model_path.c_str());
				update_whisper_model(gf);
			} else if (whisper_backend_changed) {
				obs_log(LOG_INFO, "Whisper backend changed");
				update_whisper_model(gf, true);
			}
		}
	} else {
		obs_log(LOG_INFO, "Filter not enabled, not updating whisper model.");
	}
}

void *transcription_filter_create(obs_data_t *settings, obs_source_t *filter)
{
	obs_log(LOG_INFO, "LocalVocal filter create");

	void *data = bmalloc(sizeof(struct transcription_filter_data));
	struct transcription_filter_data *gf = nullptr;
	try {
		gf = new (data) transcription_filter_data();
	} catch (const std::exception &e) {
		bfree(data);
		obs_log(LOG_ERROR, "Filter construction failed: %s", e.what());
		return nullptr;
	}
	std::unique_ptr<transcription_filter_data, decltype(&transcription_filter_destroy)>
		creation_guard(gf, transcription_filter_destroy);

	// Get the number of channels for the input source
	gf->channels = audio_output_get_channels(obs_get_audio());
	gf->sample_rate = audio_output_get_sample_rate(obs_get_audio());
	gf->frames = (size_t)((float)gf->sample_rate / (1000.0f / MAX_MS_WORK_BUFFER));
	gf->last_num_frames = 0;
	gf->min_sub_duration = (int)obs_data_get_int(settings, "min_sub_duration");
	gf->max_sub_duration = (int)obs_data_get_int(settings, "max_sub_duration");
	gf->last_sub_render_time = now_ms();
	gf->log_level = (int)obs_data_get_int(settings, "log_level");
	gf->save_srt = obs_data_get_bool(settings, "subtitle_save_srt");
	gf->truncate_output_file = obs_data_get_bool(settings, "truncate_output_file");
	gf->save_only_while_recording = obs_data_get_bool(settings, "only_while_recording");
	gf->rename_file_to_match_recording =
		obs_data_get_bool(settings, "rename_file_to_match_recording");
	gf->process_while_muted = obs_data_get_bool(settings, "process_while_muted");
	gf->buffered_output = obs_data_get_bool(settings, "buffered_output");
	gf->initial_creation = true;

	for (size_t i = 0; i < gf->channels; i++) {
		deque_init(&gf->input_buffers[i]);
	}
	deque_init(&gf->info_buffer);
	deque_init(&gf->whisper_buffer);
	deque_init(&gf->resampled_buffer);

	// allocate copy buffers
	gf->copy_buffers[0] =
		static_cast<float *>(bzalloc(gf->channels * gf->frames * sizeof(float)));
	if (gf->copy_buffers[0] == nullptr) {
		obs_log(LOG_ERROR, "Failed to allocate copy buffer");
		gf->active = false;
		return nullptr;
	}
	for (size_t c = 1; c < gf->channels; c++) { // set the channel pointers
		gf->copy_buffers[c] = gf->copy_buffers[0] + c * gf->frames;
	}
	memset(gf->copy_buffers[0], 0, gf->channels * gf->frames * sizeof(float));

	gf->context = filter;

	obs_log(gf->log_level, "channels %d, frames %d, sample_rate %d", (int)gf->channels,
		(int)gf->frames, gf->sample_rate);

	obs_log(gf->log_level, "setup audio resampler");
	struct resample_info src, dst;
	src.samples_per_sec = gf->sample_rate;
	src.format = AUDIO_FORMAT_FLOAT_PLANAR;
	src.speakers = convert_speaker_layout((uint8_t)gf->channels);

	dst.samples_per_sec = WHISPER_SAMPLE_RATE;
	dst.format = AUDIO_FORMAT_FLOAT_PLANAR;
	dst.speakers = convert_speaker_layout((uint8_t)1);

	gf->resampler_to_whisper = audio_resampler_create(&dst, &src);
	if (!gf->resampler_to_whisper) {
		obs_log(LOG_ERROR, "Failed to create resampler");
		gf->active = false;
		return nullptr;
	}

	obs_log(gf->log_level, "select existing text source routing");
	const char *subtitle_sources = obs_data_get_string(settings, "subtitle_sources");
	if (localvocal::source_choice_unset(subtitle_sources)) {
		// No General output means no second Korean GDI+ source.
		gf->text_source_name.clear();
	} else {
		gf->text_source_name = subtitle_sources;
	}
	if (localvocal::should_default_cloud_to_english(
		    obs_data_get_bool(settings, "translate_cloud"),
		    obs_data_get_string(settings, "translate_cloud_output"), subtitle_sources)) {
		obs_data_set_string(settings, "translate_cloud_output",
				    localvocal::kEnglishSubtitlesSource);
	}
	create_obs_text_source_if_needed();
	obs_log(gf->log_level, "clear paths and whisper context");
	gf->whisper_model_file_currently_loaded = "";
	gf->output_file_path = std::string("");
	gf->whisper_model_path = std::string(""); // The update function will set the model path
	gf->whisper_context = nullptr;

	signal_handler_t *sh_filter = obs_source_get_signal_handler(gf->context);
	if (sh_filter == nullptr) {
		obs_log(LOG_ERROR, "Failed to get signal handler");
		gf->active = false;
		return nullptr;
	}

	signal_handler_connect(sh_filter, "enable", enable_callback, gf);

	enumerate_gpu_devices(gf);

	obs_log(gf->log_level, "run update");
	// get the settings updated on the filter data struct
	transcription_filter_update(gf, settings);

	// handle the event OBS_FRONTEND_EVENT_RECORDING_STARTING to reset the srt sentence number
	// to match the subtitles with the recording
	obs_frontend_add_event_callback(recording_state_callback, gf);
	gf->recording_callback_registered = true;

	localvocal_translation_filter_register(gf);
	obs_log(gf->log_level, "filter created.");
	return creation_guard.release();
}

void transcription_filter_activate(void *data)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);
	obs_log(gf->log_level, "filter activated");
	gf->active = true;
}

void transcription_filter_deactivate(void *data)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);
	obs_log(gf->log_level, "filter deactivated");
	gf->active = false;
#ifdef LOCALVOCAL_NEMO_ASR
	if (gf->nemo_selected.load()) {
		gf->nemo_accept_audio = false;
		gf->nemo_input_gap = true;
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		discard_audio_input_locked(gf);
	}
#endif
#ifdef ENABLE_TRANSCRIBE_CPP
	if (gf->transcribe_running.load()) {
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		discard_audio_input_locked(gf);
	}
#endif
}

void transcription_filter_show(void *data)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);
	obs_log(gf->log_level, "filter show");
}

void transcription_filter_hide(void *data)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);
	obs_log(gf->log_level, "filter hide");
}

obs_output_add_packet_callback_t *obs_output_add_packet_callback_ = nullptr;
obs_output_remove_packet_callback_t *obs_output_remove_packet_callback_ = nullptr;

void load_packet_callback_functions()
{
	auto libobs = os_dlopen("obs");
	if (!libobs)
		return;

	auto add_callback = os_dlsym(libobs, "obs_output_add_packet_callback");
	auto remove_callback = os_dlsym(libobs, "obs_output_remove_packet_callback");
	if (!add_callback || !remove_callback)
		return;

	obs_output_add_packet_callback_ =
		reinterpret_cast<obs_output_add_packet_callback_t *>(add_callback);
	obs_output_remove_packet_callback_ =
		reinterpret_cast<obs_output_remove_packet_callback_t *>(remove_callback);

	obs_log(LOG_INFO, "loaded callbacks");
}
