#ifdef _WIN32
#define NOMINMAX
#endif

#include <obs.h>
#include <obs.hpp>
#include <obs-frontend-api.h>

#include <curl/curl.h>

#include <fstream>
#include <iomanip>
#include <regex>
#include <string>
#include <vector>
#include <filesystem>

#include "transcription-filter-callbacks.h"
#include "subtitle-overlay-policy.h"
#include "translation-hotkeys.h"
#include "translation-hotkey-policy.h"
#include "transcription-utils.h"
#include "translation/translation.h"
#include "translation/translation-includes.h"
#include "whisper-utils/whisper-language.h"
#include "whisper-utils/whisper-utils.h"
#include "whisper-utils/whisper-model-utils.h"
#include "translation/language_codes.h"
#include "translation/cloud-translation/translation-cloud.h"

bool whisper_abort_callback(void *data)
{
	// Seems like data is usually a string?
	obs_log(LOG_DEBUG, "Error in GGML processing - %s", (char *)(data));
	return false;
}

void send_caption_to_source(const std::string &target_source_name, const std::string &caption,
			    struct transcription_filter_data *gf)
{
	if (target_source_name.empty()) {
		return;
	}
	auto target = obs_get_source_by_name(target_source_name.c_str());
	if (!target) {
		obs_log(gf->log_level, "text_source target is null");
		return;
	}
	auto text_settings = obs_source_get_settings(target);
	if (text_settings) {
		obs_data_set_string(text_settings, "text", caption.c_str());
		obs_source_update(target, text_settings);
		obs_data_release(text_settings);
	}
	obs_source_release(target);
}

void audio_chunk_callback(struct transcription_filter_data *gf, const float *pcm32f_data,
			  size_t frames, int vad_state, const DetectionResultWithText &result)
{
	UNUSED_PARAMETER(gf);
	UNUSED_PARAMETER(pcm32f_data);
	UNUSED_PARAMETER(frames);
	UNUSED_PARAMETER(vad_state);
	UNUSED_PARAMETER(result);
	// stub
}

// Native translation is submitted to a separate destination worker. No inference
// or model initialization runs in this ASR callback.
static void send_sentence_to_native_translation_async(const std::string &sentence,
	transcription_filter_data *gf, const DetectionResultWithText &result,
	uint64_t possible_end_ts, uint64_t expected_generation)
{
	if (!gf->native_pipeline || !gf->native_engine || sentence.empty() ||
	    sentence.size() > localvocal::kAuditTextBytes ||
	    (expected_generation != UINT64_MAX && expected_generation != gf->caption_generation.load()))
		return;
	const auto source_code = language_codes_from_whisper.find(result.language);
	if (source_code == language_codes_from_whisper.end() ||
	    language_codes_to_whisper.find(gf->target_lang) == language_codes_to_whisper.end()) {
		obs_log(LOG_WARNING, "CT2 translation skipped: unsupported source or target language");
		return;
	}
	const std::string output = gf->translation_output.empty() ? gf->text_source_name : gf->translation_output;
	localvocal::TranslationCaptionPipeline<CloudCaptionContext>::Request request;
	request.context = {result, possible_end_ts, output};
	request.context.result.tokens.clear();
	request.final = result.result == DETECTION_RESULT_SPEECH;
	// Context-sensitive CT2 cannot safely cache by sentence alone.
	request.completion_only = !gf->cloud_caption_options.readable || output.empty();
	std::shared_ptr<obs_weak_source_t> weak;
	if (!request.completion_only) {
		auto source = obs_get_source_by_name(output.c_str());
		if (source) {
			weak = std::shared_ptr<obs_weak_source_t>(obs_source_get_weak_source(source), obs_weak_source_release);
			obs_source_release(source);
		}
		if (!weak)
			request.completion_only = true;
	}
	{
		std::lock_guard<std::mutex> lock(gf->cloud_mutex);
		if (gf->cloud_audit && request.final) {
			try {
				auto audit = std::make_shared<localvocal::CaptionAuditSource>();
				audit->filter_instance = gf->native_audit_instance;
				if (gf->context) {
					const auto *name = obs_source_get_name(gf->context);
					if (name)
						audit->filter_name = localvocal::audit_bounded_text(name, 256, audit->truncated);
				}
				audit->provider = "ctranslate2";
				audit->model = localvocal::audit_bounded_text(gf->translation_model_index, 200, audit->truncated);
				audit->source_language = result.language;
				audit->target_language = gf->target_lang;
				audit->destination = localvocal::audit_bounded_text(output, 256, audit->truncated);
				audit->whisper_text = localvocal::audit_bounded_text(result.text, localvocal::kAuditTextBytes, audit->truncated);
				audit->source_text = localvocal::audit_bounded_text(sentence, localvocal::kAuditTextBytes, audit->truncated);
				audit->asr_inference_ms = result.audit_asr_inference_ms;
				audit->asr_audio_ms = result.audit_asr_audio_ms;
				audit->asr_source_span_ms = result.audit_asr_source_span_ms;
				const auto &o = gf->cloud_caption_options;
				audit->readable = o.readable;
				audit->grouping = o.adaptive_grouping;
				audit->line_chars = o.line_chars;
				audit->cps = o.chars_per_second;
				audit->min_dwell_ms = o.min_dwell.count();
				audit->max_dwell_ms = o.max_dwell.count();
				audit->max_age_ms = o.max_age.count();
				request.publish_ack = std::make_shared<std::atomic<bool>>(false);
				request.audit = {gf->cloud_audit, std::move(audit), {}};
			} catch (...) {
				gf->cloud_audit->note_drop();
				request.audit = {};
				request.publish_ack.reset();
			}
		}
	}
	if (!request.completion_only) {
		request.grouping_key = std::to_string(reinterpret_cast<std::uintptr_t>(weak.get())) +
			"\n" + result.language + "\n" + gf->target_lang;
		request.publish = [weak, ack = request.publish_ack](const std::string &text) {
			auto target = obs_weak_source_get_source(weak.get());
			if (!target)
				return;
			auto settings = obs_source_get_settings(target);
			if (settings) {
				obs_data_set_string(settings, "text", text.c_str());
				obs_source_update(target, settings);
				obs_data_release(settings);
				if (ack)
					ack->store(true);
			}
			obs_source_release(target);
		};
	}
	const auto engine = gf->native_engine;
	const auto config = gf->native_config;
	const auto source = source_code->second;
	const auto target = gf->target_lang;
	request.translate = [engine, config, sentence, source, target, final = request.final](auto cancel, long) {
		return engine->infer(config, sentence, source, target, final, cancel);
	};
	if (!gf->native_pipeline->submit(std::move(request)))
		obs_log(LOG_WARNING, "Native translation overloaded: caption rejected; ASR retained");
}

// Configuration is copied on the inference thread. Worker closures never capture gf.
void send_sentence_to_cloud_translation_async(const std::string &sentence,
					      transcription_filter_data *gf,
					      const DetectionResultWithText &result,
					      uint64_t possible_end_ts, uint64_t expected_generation)
{
	std::lock_guard<std::mutex> lock(gf->cloud_mutex);
	// F7 blocks new submissions while F8 resumes without resetting Whisper.
	// The cloud mutex serializes this gate with pending-caption invalidation.
	const auto pause_epoch = localvocal_translation_epoch();
	if (!localvocal::cloud_submission_allowed(
		    gf->translate_cloud, localvocal::pause_epoch_is_paused(pause_epoch), !sentence.empty()) ||
	    (expected_generation != UINT64_MAX && expected_generation != gf->caption_generation.load()) ||
	    (result.translation_pause_epoch != UINT64_MAX &&
	     !localvocal::cloud_audio_epoch_matches(result.translation_pause_epoch, pause_epoch)))
		return;
	auto config = gf->translate_cloud_config;
	const auto target_language = gf->translate_cloud_target_language;
	const auto source_language = result.language;
	if (config.provider == "openai" || config.provider == "compatible") {
		if (result.result != DETECTION_RESULT_SPEECH)
			return; // Finalized utterances only; never pollute discourse with partials.
		if (gf->openai_context_sentences > 0) {
			if (gf->openai_context_source_language != source_language) {
				gf->openai_speech_context.clear();
				gf->openai_context_source_language = source_language;
			}
			config.openai_context = gf->openai_speech_context.snapshot(
				static_cast<size_t>(gf->openai_context_sentences));
			gf->openai_speech_context.remember(sentence);
		}
	}
	const std::string output = localvocal::cloud_destination_or_none(
		gf->translate_cloud_output.c_str());
	if (output.empty()) {
		obs_log(LOG_WARNING,
			"Cloud translation has no destination; select an output in Cloud Translation settings");
		return;
	}
	auto source = obs_get_source_by_name(output.c_str());
	if (!source)
		return;
	std::shared_ptr<obs_weak_source_t> weak(obs_source_get_weak_source(source),
						obs_weak_source_release);
	obs_source_release(source);
	localvocal::CloudCaptionPipeline<CloudCaptionContext>::Request request;
	request.cache_key = cloud_cache_key(config, source_language, target_language, sentence);
	request.context = {result, possible_end_ts, output};
	request.final = result.result == DETECTION_RESULT_SPEECH;
	// The weak handle identifies the actual OBS destination, even if its name is reused.
	request.grouping_key = std::to_string(reinterpret_cast<std::uintptr_t>(weak.get())) +
		"\n" + source_language + "\n" + target_language;
	if (gf->cloud_audit && request.final) {
		try {
			auto source = std::make_shared<localvocal::CaptionAuditSource>();
			source->filter_instance = gf->audit_filter_instance;
			if (gf->context) {
				const char *name = obs_source_get_name(gf->context);
				if (name)
					source->filter_name = localvocal::audit_bounded_text(name, 256, source->truncated);
			}
			source->provider = localvocal::audit_bounded_text(config.provider, 64, source->truncated);
			if (config.provider == "openai" || config.provider == "compatible" || config.provider == "claude")
				source->model = localvocal::audit_bounded_text(config.model, 200, source->truncated);
			if (config.provider == "compatible")
				source->profile = localvocal::audit_bounded_text(config.chat_profile_id, 64, source->truncated);
			source->source_language = localvocal::audit_bounded_text(source_language, 64, source->truncated);
			source->target_language = localvocal::audit_bounded_text(target_language, 64, source->truncated);
			source->destination = localvocal::audit_bounded_text(output, 256, source->truncated);
			source->whisper_text = localvocal::audit_bounded_text(result.text,
				localvocal::kAuditTextBytes, source->truncated);
			source->source_text = localvocal::audit_bounded_text(sentence,
				localvocal::kAuditTextBytes, source->truncated);
			source->asr_inference_ms = result.audit_asr_inference_ms;
			source->asr_audio_ms = result.audit_asr_audio_ms;
			source->asr_source_span_ms = result.audit_asr_source_span_ms;
			const auto &o = gf->cloud_caption_options;
			source->readable = o.readable;
			source->grouping = o.adaptive_grouping;
			source->line_chars = o.line_chars;
			source->cps = o.chars_per_second;
			source->min_dwell_ms = o.min_dwell.count();
			source->max_dwell_ms = o.max_dwell.count();
			source->max_age_ms = o.max_age.count();
			config.audit_usage = std::make_shared<localvocal::CaptionAuditUsage>();
			request.publish_ack = std::make_shared<std::atomic<bool>>(false);
			request.audit = {gf->cloud_audit, std::move(source), config.audit_usage};
		} catch (...) {
			gf->cloud_audit->note_drop();
			config.audit_usage.reset();
			request.publish_ack.reset();
		}
	}
	request.translate = [config, sentence, target_language,
			     source_language](auto cancelled, long remaining_ms) mutable {
		if (cancelled->load() || localvocal_translation_is_paused())
			return std::string{};
		config.cancelled = std::move(cancelled);
		config.timeout_ms = std::min(5000L, remaining_ms);
		// OpenAI already exposes cumulative counters on this filter's sole worker.
		// Snapshot deltas without changing its Responses-specific source files.
		const auto tracker = config.provider == "openai" ? config.openai_usage : nullptr;
		const auto input_before = tracker ? tracker->input_tokens.load() : 0;
		const auto output_before = tracker ? tracker->output_tokens.load() : 0;
		const auto cached_before = tracker ? tracker->cached_tokens.load() : 0;
		const auto cost_before = tracker ? tracker->estimated_nano_usd.load() : 0;
		const auto requests_before = tracker ? tracker->requests.load() : 0;
		auto translated = translate_cloud(config, sentence, target_language, source_language);
		if (config.audit_usage && tracker && tracker->requests.load() > requests_before) {
			const auto input = tracker->input_tokens.load() - input_before;
			const auto output = tracker->output_tokens.load() - output_before;
			if (input != 0 || output != 0) {
				config.audit_usage->input_tokens = input;
				config.audit_usage->output_tokens = output;
				config.audit_usage->cached_input_tokens = tracker->cached_tokens.load() - cached_before;
				if (config.model == "gpt-6-luna" || config.model == "gpt-6.1-terra")
					config.audit_usage->estimated_nano_usd = tracker->estimated_nano_usd.load() - cost_before;
			}
		}
		return translated;
	};
	request.publish = [weak, ack = request.publish_ack](const std::string &text) {
		auto target = obs_weak_source_get_source(weak.get());
		if (!target)
			return;
		auto settings = obs_source_get_settings(target);
		if (settings) {
			obs_data_set_string(settings, "text", text.c_str());
			obs_source_update(target, settings);
			obs_data_release(settings);
			if (ack)
				ack->store(true);
		}
		obs_source_release(target);
	};
	if (!gf->cloud_pipeline.submit(std::move(request)))
		obs_log(LOG_WARNING,
			"Cloud captions overloaded: final/partial rejected; Korean transcription retained");
}

void send_sentence_to_file(struct transcription_filter_data *gf,
			   const DetectionResultWithText &result, const std::string &sentence,
			   const std::string &file_path, bool bump_sentence_number)
{
	// Check if we should save the sentence
	if (gf->save_only_while_recording && !obs_frontend_recording_active()) {
		// We are not recording, do not save the sentence to file
		return;
	}

	// should the file be truncated?
	std::ios_base::openmode openmode = std::ios::out;
	if (gf->truncate_output_file) {
		openmode |= std::ios::trunc;
	} else {
		openmode |= std::ios::app;
	}
	if (!gf->save_srt) {
		obs_log(gf->log_level, "Saving sentence '%s' to file %s", sentence.c_str(),
			gf->output_file_path.c_str());
		// Write raw sentence to text file (non-srt format)
		try {
			std::ofstream output_file(file_path, openmode);
			output_file << sentence << std::endl;
			output_file.close();
		} catch (const std::ofstream::failure &e) {
			obs_log(LOG_ERROR, "Exception opening/writing/closing file: %s", e.what());
		}
	} else {
		if (result.end_timestamp_ms <= result.start_timestamp_ms) {
			// No timestamps, do not save the sentence to srt
			return;
		}

		obs_log(gf->log_level, "Saving sentence to file %s, sentence #%d",
			file_path.c_str(), gf->sentence_number);
		// Append sentence to file in .srt format
		std::ofstream output_file(file_path, openmode);
		output_file << gf->sentence_number << std::endl;
		// use the start and end timestamps to calculate the start and end time in srt format
		auto format_ts_for_srt = [](std::ofstream &output_stream, uint64_t ts) {
			uint64_t time_s = ts / 1000;
			uint64_t time_m = time_s / 60;
			uint64_t time_h = time_m / 60;
			uint64_t time_ms_rem = ts % 1000;
			uint64_t time_s_rem = time_s % 60;
			uint64_t time_m_rem = time_m % 60;
			uint64_t time_h_rem = time_h % 60;
			output_stream << std::setfill('0') << std::setw(2) << time_h_rem << ":"
				      << std::setfill('0') << std::setw(2) << time_m_rem << ":"
				      << std::setfill('0') << std::setw(2) << time_s_rem << ","
				      << std::setfill('0') << std::setw(3) << time_ms_rem;
		};
		format_ts_for_srt(output_file, result.start_timestamp_ms);
		output_file << " --> ";
		format_ts_for_srt(output_file, result.end_timestamp_ms);
		output_file << std::endl;

		output_file << sentence << std::endl;
		output_file << std::endl;
		output_file.close();

		if (bump_sentence_number) {
			gf->sentence_number++;
		}
	}
}

void send_translated_sentence_to_file(struct transcription_filter_data *gf,
				      const DetectionResultWithText &result,
				      const std::string &translated_sentence,
				      const std::string &target_lang)
{
	// if translation is enabled, save the translated sentence to another file
	if (translated_sentence.empty()) {
		obs_log(gf->log_level, "Translation is empty, not saving to file");
	} else {
		// add a postfix to the file name (without extension) with the translation target language
		std::string translated_file_path = "";
		std::string output_file_path = gf->output_file_path;
		auto point_pos = output_file_path.find_last_of(".");
		std::string file_extension = point_pos != output_file_path.npos
						     ? output_file_path.substr(point_pos + 1)
						     : "";
		std::string file_name =
			output_file_path.substr(0, output_file_path.find_last_of("."));
		translated_file_path = file_name + "_" + target_lang + "." + file_extension;
		send_sentence_to_file(gf, result, translated_sentence, translated_file_path, false);
	}
}

void send_caption_to_stream(DetectionResultWithText result, const std::string &str_copy,
			    struct transcription_filter_data *gf)
{
	obs_output_t *streaming_output = obs_frontend_get_streaming_output();
	if (streaming_output) {
		// calculate the duration in seconds
		const auto span = localvocal::ordered_duration(result.start_timestamp_ms, result.end_timestamp_ms);
		if (!span || !*span) {
			obs_output_release(streaming_output);
			return;
		}
		const double duration = static_cast<double>(*span) / 1000.0;
		// prevent the duration from being too short or too long
		const double effective_duration = std::min(std::max(2.0, duration), 7.0);
		obs_log(gf->log_level,
			"Sending caption to streaming output: %s (raw duration %.3f, effective duration %.3f)",
			str_copy.c_str(), duration, effective_duration);
		// TODO: find out why setting short duration does not work
		obs_output_output_caption_text2(streaming_output, str_copy.c_str(),
						effective_duration);
		obs_output_release(streaming_output);
	}
}

#ifdef ENABLE_WEBVTT
void send_caption_to_webvtt(uint64_t possible_end_ts_ms, DetectionResultWithText result,
			    const std::string &str_copy, transcription_filter_data &gf)
{
	auto lock = std::unique_lock(gf.active_outputs_mutex);
	for (auto &output : gf.active_outputs) {
		if (!gf.webvtt_caption_to_recording &&
		    output.output_type == transcription_filter_data::webvtt_output_type::Recording)
			continue;
		if (!gf.webvtt_caption_to_stream &&
		    output.output_type == transcription_filter_data::webvtt_output_type::Streaming)
			continue;

		auto lang_to_track = output.language_to_track.find(result.language);
		if (lang_to_track == output.language_to_track.end())
			continue;

		for (size_t i = 0; i < MAX_OUTPUT_VIDEO_ENCODERS; i++) {
			auto &muxer = output.webvtt_muxer[i];
			if (!muxer)
				continue;

			const auto duration = localvocal::ordered_duration(result.start_timestamp_ms, result.end_timestamp_ms);
			if (!duration)
				continue;
			const auto cue = localvocal::output_cue(possible_end_ts_ms, *duration, output.start_timestamp_ms);
			if (!cue)
				continue;
			webvtt_muxer_add_cue(muxer.get(), lang_to_track->second, cue->start, cue->end,
					     str_copy.c_str());
		}
	}
}
#endif

void output_text(struct transcription_filter_data *gf, const DetectionResultWithText &result,
		 uint64_t possible_end_ts, std::string text, std::string output_source,
		 TranslationType translation_type, bool display_output = true)
{
	try {
		obs_log(LOG_DEBUG, "-- outputting text (translation: %d) -- %s", translation_type,
			text.c_str());
		if (display_output && gf->buffered_output) {
			obs_log(LOG_DEBUG, "-- buffered text output -- %s", text.c_str());
			TokenBufferThread *monitor;
			switch (translation_type) {
			case NO_TRANSLATION:
				monitor = &gf->captions_monitor;
				break;
			case LOCAL_TRANSLATION:
				monitor = &gf->translation_monitor;
				break;
			case CLOUD_TRANSLATION:
				monitor = &gf->cloud_translation_monitor;
				break;
			default:
				monitor = nullptr;
			}
			if (monitor != nullptr) {
				monitor->addSentenceFromStdString(
					text, get_time_point_from_ms(result.start_timestamp_ms),
					get_time_point_from_ms(result.end_timestamp_ms),
					result.result == DETECTION_RESULT_PARTIAL);
			}
		} else if (display_output) {
			// non-buffered output - send the sentence to the selected source
			obs_log(LOG_DEBUG, "-- text output to source %s -- %s",
				output_source.c_str(), text.c_str());
			send_caption_to_source(output_source, text, gf);
		}

		if (gf->caption_to_stream && translation_type == NO_TRANSLATION &&
		    result.result == DETECTION_RESULT_SPEECH) {
			// TODO: add support for partial transcriptions
			if (output_source == gf->text_source_name) {
				obs_log(LOG_DEBUG, "-- stream captions output -- %s", text.c_str());
				send_caption_to_stream(result, text, gf);
			}
		}

		if (gf->save_to_file && gf->output_file_path != "" &&
		    result.result == DETECTION_RESULT_SPEECH) {
			obs_log(LOG_DEBUG, "-- file output -- %s", text.c_str());
			send_sentence_to_file(gf, result, text, gf->output_file_path, true);
		}
#ifdef ENABLE_WEBVTT
		if (result.result == DETECTION_RESULT_SPEECH) {
			obs_log(LOG_DEBUG, "-- webvtt output -- %s", text.c_str());
			if (translation_type == NO_TRANSLATION) {
				send_caption_to_webvtt(possible_end_ts, result, text, *gf);
			} else {
				auto target_language_code =
					translation_type == LOCAL_TRANSLATION
						? gf->target_lang
						: gf->translate_cloud_target_language;
				auto target_lang =
					language_codes_to_whisper.find(target_language_code);
				if (target_lang != language_codes_to_whisper.end()) {
					auto res_copy = result;
					res_copy.language = target_lang->second;
					send_caption_to_webvtt(possible_end_ts, res_copy, text,
							       *gf);
				}
			}
		}
#endif
	} catch (const std::exception &e) {
		obs_log(LOG_ERROR, "Error outputting text: %s", e.what());
	} catch (...) {
		obs_log(LOG_ERROR, "Error outputting text");
	}
}

// Archival outputs stay on the inference thread, independent of screen dwell/skips.
void drain_cloud_captions(transcription_filter_data *gf)
{
	std::lock_guard<std::mutex> settings_lock(gf->settings_mutex);
	std::lock_guard<std::mutex> lock(gf->cloud_mutex);
	if (gf->pause_context_window.expired(localvocal::PauseContextWindow::Clock::now())) {
		gf->pause_context_window.invalidate();
		localvocal::emit_caption_runtime_audit(gf->cloud_audit, "pause_context_expired",
			gf->audit_filter_instance, gf->caption_generation.load(), gf->openai_speech_context.size());
		gf->openai_speech_context.clear();
		gf->openai_context_source_language.clear();
		obs_log(LOG_INFO, "Translation pause context expired for filter %llu",
			static_cast<unsigned long long>(gf->audit_filter_instance));
	}
	for (const auto &completed : gf->cloud_pipeline.take_completed()) {
		output_text(gf, completed.context.result, completed.context.possible_end_ts,
			    completed.text, completed.context.output_source, CLOUD_TRANSLATION,
			    false);
		obs_log(LOG_INFO,
			"Cloud caption sequence %llu: queue=%lld ms translation=%lld ms output_bytes=%zu",
			static_cast<unsigned long long>(completed.sequence),
			static_cast<long long>(completed.queue_time.count()),
			static_cast<long long>(completed.translation_time.count()),
			completed.text.size());
	}
	if (gf->native_pipeline) {
		for (const auto &completed : gf->native_pipeline->take_completed()) {
			const bool display = completed.completion_only &&
				localvocal::TranslationCaptionPipeline<CloudCaptionContext>::Clock::now() < completed.expires_at;
			if (display || completed.context.result.result == DETECTION_RESULT_SPEECH)
				output_text(gf, completed.context.result, completed.context.possible_end_ts,
					    completed.text, completed.context.output_source, LOCAL_TRANSLATION, display);
			obs_log(LOG_INFO, "Native caption sequence %llu: queue=%lld ms translation=%lld ms output_bytes=%zu",
				static_cast<unsigned long long>(completed.sequence),
				static_cast<long long>(completed.queue_time.count()),
				static_cast<long long>(completed.translation_time.count()), completed.text.size());
		}
	}
	const auto stats = gf->cloud_pipeline.stats();
	const auto &prior = gf->cloud_reported_stats;
	if (stats.failed != prior.failed || stats.expired != prior.expired ||
	    stats.rejected != prior.rejected || stats.archive_overflow != prior.archive_overflow)
		obs_log(LOG_WARNING,
			"Cloud caption gaps: failed=%llu expired=%llu rejected=%llu archive_overflow=%llu pending=%zu ready=%zu",
			static_cast<unsigned long long>(stats.failed),
			static_cast<unsigned long long>(stats.expired),
			static_cast<unsigned long long>(stats.rejected),
			static_cast<unsigned long long>(stats.archive_overflow), stats.pending,
			stats.ready);
	if (stats.grouped != prior.grouped)
		obs_log(LOG_INFO, "Cloud caption grouping: filter=%llu additional_segments=%llu",
			static_cast<unsigned long long>(gf->audit_filter_instance),
			static_cast<unsigned long long>(stats.grouped));
	gf->cloud_reported_stats = stats;
}

void set_text_callback(uint64_t possible_end_ts, struct transcription_filter_data *gf,
		       const DetectionResultWithText &resultIn, uint64_t expected_generation)
{
	std::lock_guard<std::mutex> settings_lock(gf->settings_mutex);
	if (expected_generation != UINT64_MAX && expected_generation != gf->caption_generation)
		return;
#ifdef LOCALVOCAL_NEMO_ASR
	if (gf->nemo_selected.load() &&
	    (!gf->nemo_running.load() || gf->nemo_input_gap.load() || gf->clear_buffers.load() ||
	     !gf->active.load() || gf->nemo_muted.load()))
		return;
#endif
	DetectionResultWithText result = resultIn;

	std::string str_copy = result.text;

	// recondition the text - only if the output is not English
	if (
#ifdef LOCALVOCAL_NEMO_ASR
	    gf->nemo_selected.load() ? result.language != "en" :
#endif
#ifdef ENABLE_TRANSCRIBE_CPP
	    gf->transcribe_running.load() ? result.language != "en" :
#endif
	    (gf->whisper_params.language != nullptr && strcmp(gf->whisper_params.language, "en") != 0)) {
		str_copy = fix_utf8(str_copy);
	} else {
		// only remove leading and trailing non-alphanumeric characters if the output is English
		str_copy = remove_leading_trailing_nonalpha(str_copy);
	}

	// if suppression is enabled, check if the text is in the suppression list
	if (!gf->filter_words_replace.empty()) {
		const std::string original_str_copy = str_copy;
		// check if the text is in the suppression list
		for (const auto &filter_words : gf->filter_words_replace) {
			// if filter exists within str_copy, replace it with the replacement
			str_copy = std::regex_replace(str_copy,
						      std::regex(std::get<0>(filter_words),
								 std::regex_constants::icase),
						      std::get<1>(filter_words));
		}
		// if the text was modified, log the original and modified text
		if (original_str_copy != str_copy) {
			obs_log(gf->log_level, "------ Suppressed text: '%s' -> '%s'",
				original_str_copy.c_str(), str_copy.c_str());
		}
	}

#ifdef ENABLE_WEBVTT
	if (result.result == DETECTION_RESULT_SPEECH)
		send_caption_to_webvtt(possible_end_ts, result, str_copy, *gf);
#endif

	bool should_translate_cloud = (gf->translate_cloud_only_full_sentences
					       ? result.result == DETECTION_RESULT_SPEECH
					       : true) &&
				      gf->translate_cloud;
	bool should_translate_local = (gf->translate_only_full_sentences
					       ? result.result == DETECTION_RESULT_SPEECH
					       : true) &&
				      gf->translate;

	const auto native_output = gf->translation_output.empty() ? gf->text_source_name : gf->translation_output;
	bool cloud_translation_overrides_local =
		gf->translate_cloud && localvocal::same_configured_text_source(
				       gf->translate_cloud_output.c_str(), native_output.c_str());

	if (should_translate_cloud)
		send_sentence_to_cloud_translation_async(str_copy, gf, result, possible_end_ts, expected_generation);

	if (should_translate_local && !cloud_translation_overrides_local &&
	    (result.result == DETECTION_RESULT_SPEECH || result.result == DETECTION_RESULT_PARTIAL))
		send_sentence_to_native_translation_async(str_copy, gf, result, possible_end_ts, expected_generation);

	obs_log(gf->log_level, "gf->translation_output: %s", gf->translation_output.c_str());
	obs_log(gf->log_level, "gf->text_source_name: %s", gf->text_source_name.c_str());

	bool cloud_translate_outputs_to_default_source = localvocal::same_configured_text_source(
		gf->translate_cloud_output.c_str(), gf->text_source_name.c_str());
	bool local_translate_outputs_to_default_source =
		gf->translation_output.empty() || (gf->translation_output == gf->text_source_name);
	bool cloud_translation_overrides_captions = gf->translate_cloud &&
						    cloud_translate_outputs_to_default_source;
	bool local_translation_overrides_captions = should_translate_local &&
						    local_translate_outputs_to_default_source;
	if (cloud_translation_overrides_captions) {
		obs_log(gf->log_level,
			"Skipping caption output as cloud translation outputs to same source");
	} else if (local_translation_overrides_captions) {
		obs_log(gf->log_level,
			"Skipping caption output as local translation outputs to same source");
	} else {
		// not translating or translation outputting to separate source
		output_text(gf, result, possible_end_ts, str_copy, gf->text_source_name,
			    NO_TRANSLATION);
	}

	if (!result.text.empty() && (result.result == DETECTION_RESULT_SPEECH ||
				     result.result == DETECTION_RESULT_PARTIAL)) {
		gf->last_sub_render_time = now_ms();
		gf->cleared_last_sub = false;
		if (result.result == DETECTION_RESULT_SPEECH) {
			obs_log(LOG_DEBUG, "-- store whisper transcription output -- %s",
				result.text.c_str());
			// save the last subtitle if it was a full sentence
			gf->last_transcription_sentence.push_back(result.text);
			// remove the oldest sentence if the buffer is too long
			while (gf->last_transcription_sentence.size() >
			       (size_t)gf->n_context_sentences) {
				gf->last_transcription_sentence.pop_front();
			}
		}
	}
};

#ifdef ENABLE_WEBVTT
void output_packet_added_callback(obs_output_t *output, struct encoder_packet *pkt,
				  struct encoder_packet_time *pkt_time, void *param)
{
	if (!pkt || !pkt_time)
		return;
	if (pkt->type != OBS_ENCODER_VIDEO)
		return;
	if (pkt->track_idx >= MAX_OUTPUT_VIDEO_ENCODERS)
		return;

	auto &gf = *static_cast<transcription_filter_data *>(param);
	auto lock = std::unique_lock(gf.active_outputs_mutex);
	auto it = std::find_if(gf.active_outputs.begin(), gf.active_outputs.end(), [&](auto &val) {
		return obs_weak_output_references_output(val.output, output);
	});
	if (it == gf.active_outputs.end())
		return;

	if (!it->initialized) {
		it->initialized = true;
		auto settings_lock = std::unique_lock(gf.webvtt_settings_mutex);
		for (size_t i = 0; i < MAX_OUTPUT_VIDEO_ENCODERS; i++) {
			auto encoder = obs_output_get_video_encoder2(output, i);
			if (!encoder)
				continue;

			auto &codec_flavor = it->codec_flavor[i];
			if (strcmp(obs_encoder_get_codec(encoder), "h264") == 0) {
				codec_flavor = H264AnnexB;
			} else if (strcmp(obs_encoder_get_codec(encoder), "av1") == 0) {
				codec_flavor = AV1OBUs;
			} else if (strcmp(obs_encoder_get_codec(encoder), "hevc") == 0) {
				codec_flavor = H265AnnexB;
			} else {
				continue;
			}

			auto video = obs_encoder_video(encoder);
			auto voi = video_output_get_info(video);

			auto muxer_builder = webvtt_create_muxer_builder(
				gf.latency_to_video_in_msecs, gf.send_frequency_hz,
				util_mul_div64(1000000000ULL, voi->fps_den, voi->fps_num));
			uint8_t track_index = 0;
			// FIXME: this may be too lazy, i.e. languages should probably be locked in the signal handler instead
			for (auto &lang : gf.active_languages) {
				auto lang_it = whisper_available_lang.find(lang);
				if (lang_it == whisper_available_lang.end()) {
					obs_log(LOG_WARNING,
						"requested language '%s' unknown, track not added",
						lang.c_str());
					continue;
				}

				webvtt_muxer_builder_add_track(muxer_builder, false, false, false,
							       lang_it->second.c_str(),
							       lang.c_str(), nullptr, nullptr);
				it->language_to_track[lang] = track_index++;
			}
			it->webvtt_muxer[i].reset(webvtt_muxer_builder_create_muxer(muxer_builder));
		}
	}

	auto &muxer = it->webvtt_muxer[pkt->track_idx];
	if (!muxer)
		return;

	std::unique_ptr<WebvttBuffer, webvtt_buffer_deleter> buffer{
		webvtt_muxer_try_mux_into_bytestream(muxer.get(), pkt_time->cts, pkt->keyframe,
						     it->codec_flavor[pkt->track_idx])};

	if (!buffer)
		return;

	long ref = 1;

	DARRAY(uint8_t) out_data;
	da_init(out_data);
	da_reserve(out_data, sizeof(ref) + pkt->size + webvtt_buffer_length(buffer.get()));

	// Copy the original packet
	da_push_back_array(out_data, (uint8_t *)&ref, sizeof(ref));
	da_push_back_array(out_data, pkt->data, pkt->size);
	da_push_back_array(out_data, webvtt_buffer_data(buffer.get()),
			   webvtt_buffer_length(buffer.get()));

	auto old_pkt = *pkt;
	obs_encoder_packet_release(pkt);
	*pkt = old_pkt;

	pkt->data = (uint8_t *)out_data.array + sizeof(ref);
	pkt->size = out_data.num - sizeof(ref);
}

void add_webvtt_output(transcription_filter_data &gf, obs_output_t *output,
		       transcription_filter_data::webvtt_output_type output_type)
{
	if (!obs_output_add_packet_callback_)
		return;

	if (!gf.webvtt_caption_to_recording &&
	    output_type == transcription_filter_data::webvtt_output_type::Recording)
		return;
	if (!gf.webvtt_caption_to_stream &&
	    output_type == transcription_filter_data::webvtt_output_type::Streaming)
		return;

	auto start_ms = now_ms();

	auto lock = std::unique_lock(gf.active_outputs_mutex);
	gf.active_outputs.push_back({});
	auto &entry = gf.active_outputs.back();
	entry.output = obs_output_get_weak_output(output);
	entry.output_type = output_type;
	entry.start_timestamp_ms = start_ms;
	obs_output_add_packet_callback_(output, output_packet_added_callback, &gf);
}

void remove_webvtt_output(transcription_filter_data &gf, obs_output_t *output)
{
	if (!obs_output_remove_packet_callback_)
		return;

	auto lock = std::unique_lock(gf.active_outputs_mutex);
	for (auto iter = gf.active_outputs.begin(); iter != gf.active_outputs.end(); iter++) {
		auto &webvtt_output = *iter;
		if (!obs_weak_output_references_output(webvtt_output.output, output))
			continue;

		obs_output_remove_packet_callback_(output, output_packet_added_callback, &gf);
		gf.active_outputs.erase(iter);
		return;
	}
}

void remove_all_webvtt_outputs(std::unique_lock<std::mutex> & /*active_outputs_lock*/,
			       transcription_filter_data &gf)
{
	for (auto &output : gf.active_outputs) {
		auto obs_output = OBSOutputAutoRelease{obs_weak_output_get_output(output.output)};
		if (!obs_output)
			continue;

		obs_output_remove_packet_callback_(obs_output, output_packet_added_callback, &gf);
	}
}
#endif

/**
 * @brief Callback function to handle recording state changes in OBS.
 *
 * This function is triggered by OBS frontend events related to recording state changes.
 * It performs actions based on whether the recording is starting or stopping.
 *
 * @param event The OBS frontend event indicating the recording state change.
 * @param data Pointer to user data, expected to be a struct transcription_filter_data.
 *
 * When the recording is starting:
 * - If saving SRT files and saving only while recording is enabled, it resets the SRT file,
 *   truncates the existing file, and initializes the sentence number and start timestamp.
 *
 * When the recording is stopping:
 * - If saving only while recording or renaming the file to match the recording is not enabled, it returns immediately.
 * - Otherwise, it renames the output file to match the recording file name with the appropriate extension.
 */
void recording_state_callback(enum obs_frontend_event event, void *data)
{
	struct transcription_filter_data *gf_ =
		static_cast<struct transcription_filter_data *>(data);
	if (event == OBS_FRONTEND_EVENT_RECORDING_STARTING) {
#ifdef ENABLE_WEBVTT
		add_webvtt_output(*gf_, OBSOutputAutoRelease{obs_frontend_get_recording_output()},
				  transcription_filter_data::webvtt_output_type::Recording);
#endif
		if (gf_->save_srt && gf_->save_only_while_recording &&
		    gf_->output_file_path != "") {
			obs_log(gf_->log_level, "Recording started. Resetting srt file.");
			// truncate file if it exists
			if (std::ifstream(gf_->output_file_path)) {
				std::ofstream output_file(gf_->output_file_path,
							  std::ios::out | std::ios::trunc);
				output_file.close();
			}
			gf_->sentence_number = 1;
			{
				std::lock_guard<std::mutex> audio_lock(gf_->whisper_buf_mutex);
				gf_->start_timestamp_ms = now_ms();
				discard_audio_input_locked(gf_, true);
			}
		}
	} else if (event == OBS_FRONTEND_EVENT_RECORDING_STOPPING) {
#ifdef ENABLE_WEBVTT
		remove_webvtt_output(*gf_,
				     OBSOutputAutoRelease{obs_frontend_get_recording_output()});
#endif
	} else if (event == OBS_FRONTEND_EVENT_RECORDING_STOPPED) {
		if (!gf_->save_only_while_recording || !gf_->rename_file_to_match_recording) {
			return;
		}

		namespace fs = std::filesystem;

		fs::path outputPath(gf_->output_file_path);

		try {
			if (!std::filesystem::exists(outputPath)) {
				obs_log(gf_->log_level, "Output file is empty");
				return;
			}

			char *recordingFileName = obs_frontend_get_last_recording();
			std::string recordingFileNameStr(recordingFileName);
			bfree(recordingFileName);

			fs::path recordingPath(recordingFileNameStr);
			fs::path newPath = recordingPath.stem();

			if (gf_->save_srt) {
				obs_log(gf_->log_level, "Recording stopped. Rename srt file.");
				newPath.replace_extension(".srt");
			} else {
				obs_log(gf_->log_level,
					"Recording stopped. Rename transcript file.");
				std::string newExtension = outputPath.extension().string();

				if (newExtension == recordingPath.extension().string()) {
					newExtension += ".txt";
				}

				newPath.replace_extension(newExtension);
			}

			// make sure newPath is next to the recording file
			newPath = recordingPath.parent_path() / newPath.filename();

			fs::rename(outputPath, newPath);
		} catch (const std::filesystem::filesystem_error &e) {
			obs_log(LOG_ERROR, "Error renaming output file - %s", e.what());
		}
	} else if (event == OBS_FRONTEND_EVENT_STREAMING_STARTING) {
#ifdef ENABLE_WEBVTT
		add_webvtt_output(*gf_, OBSOutputAutoRelease{obs_frontend_get_streaming_output()},
				  transcription_filter_data::webvtt_output_type::Streaming);
#endif
	} else if (event == OBS_FRONTEND_EVENT_STREAMING_STOPPING) {
#ifdef ENABLE_WEBVTT
		remove_webvtt_output(*gf_,
				     OBSOutputAutoRelease{obs_frontend_get_streaming_output()});
#endif
	}
}

void clear_current_caption(transcription_filter_data *gf_, bool reset_cloud)
{
	std::lock_guard<std::mutex> settings_lock(gf_->settings_mutex);
	if (reset_cloud)
		++gf_->caption_generation;
	const bool native_presenter_active = gf_->translate && gf_->native_pipeline &&
		gf_->cloud_caption_options.readable;
	if (gf_->native_pipeline && (reset_cloud || !native_presenter_active))
		gf_->native_pipeline->reset();
	if (gf_->captions_monitor.isEnabled()) {
		gf_->captions_monitor.clear();
		gf_->translation_monitor.clear();
		gf_->cloud_translation_monitor.clear();
	}
	{
		std::lock_guard<std::mutex> lock(gf_->cloud_mutex);
		const auto &cloud_output = gf_->translate_cloud_output;
		if (reset_cloud) {
			gf_->cloud_pipeline.reset();
			gf_->openai_speech_context.clear();
			gf_->openai_context_source_language.clear();
			gf_->pause_context_window.invalidate();
		}
		const auto native_output = gf_->translation_output.empty() ? gf_->text_source_name : gf_->translation_output;
		if (reset_cloud || ((!gf_->translate_cloud || gf_->text_source_name != cloud_output) &&
		    (!native_presenter_active || gf_->text_source_name != native_output)))
			send_caption_to_source(gf_->text_source_name, "", gf_);
		if (reset_cloud || ((!gf_->translate_cloud || gf_->translation_output != cloud_output) &&
		    (!native_presenter_active || gf_->translation_output != native_output)))
			send_caption_to_source(gf_->translation_output, "", gf_);
		if (reset_cloud)
			send_caption_to_source(gf_->translate_cloud_output, "", gf_);
	}
	// reset translation context
	gf_->last_text_for_translation = "";
	gf_->last_text_translation = "";
	gf_->translation_ctx.last_input_tokens.clear();
	gf_->translation_ctx.last_translation_tokens.clear();
	gf_->last_transcription_sentence.clear();
	gf_->cleared_last_sub = true;
}

void reset_caption_state(transcription_filter_data *gf_)
{
	clear_current_caption(gf_);
	// Flush matching input metadata and request an ASR-owned reset.
	{
		std::lock_guard<std::mutex> lock(gf_->whisper_buf_mutex);
		discard_audio_input_locked(gf_);
	}
}

void media_play_callback(void *data_, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	transcription_filter_data *gf_ = static_cast<struct transcription_filter_data *>(data_);
	obs_log(gf_->log_level, "media_play");
	gf_->active = true;
}

void media_started_callback(void *data_, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	transcription_filter_data *gf_ = static_cast<struct transcription_filter_data *>(data_);
	obs_log(gf_->log_level, "media_started");
	gf_->active = true;
	reset_caption_state(gf_);
}

void media_pause_callback(void *data_, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	transcription_filter_data *gf_ = static_cast<struct transcription_filter_data *>(data_);
	obs_log(gf_->log_level, "media_pause");
	gf_->active = false;
#ifdef LOCALVOCAL_NEMO_ASR
	if (gf_->nemo_selected.load()) {
		gf_->nemo_accept_audio = false;
		gf_->nemo_input_gap = true;
		reset_caption_state(gf_);
	}
#endif
#ifdef ENABLE_TRANSCRIBE_CPP
	if (gf_->transcribe_running.load())
		reset_caption_state(gf_);
#endif
}

void media_restart_callback(void *data_, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	transcription_filter_data *gf_ = static_cast<struct transcription_filter_data *>(data_);
	obs_log(gf_->log_level, "media_restart");
	gf_->active = true;
	reset_caption_state(gf_);
}

void media_stopped_callback(void *data_, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	transcription_filter_data *gf_ = static_cast<struct transcription_filter_data *>(data_);
	obs_log(gf_->log_level, "media_stopped");
	gf_->active = false;
	reset_caption_state(gf_);
}

void enable_callback(void *data_, calldata_t *cd)
{
	transcription_filter_data *gf_ = static_cast<struct transcription_filter_data *>(data_);
	bool enable = calldata_bool(cd, "enabled");
	if (enable) {
		obs_log(gf_->log_level, "enable_callback: enable");
		gf_->active = true;
		reset_caption_state(gf_);
		// Reapply saved settings so cancelled native/Whisper loads restart on enable.
		obs_source_update(gf_->context, nullptr);
	} else {
		obs_log(gf_->log_level, "enable_callback: disable");
		gf_->active = false;
		gf_->model_callbacks->cancel(0);
		gf_->model_callbacks->cancel(1);
		reset_caption_state(gf_);
		shutdown_whisper_thread(gf_);
	}
}
