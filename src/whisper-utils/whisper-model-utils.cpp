#ifdef _WIN32
#define NOMINMAX
#endif

#include <obs-module.h>
#include <filesystem>
#include <system_error>

#include "whisper-utils.h"
#include "whisper-processing.h"
#ifdef ENABLE_TRANSCRIBE_CPP
#include "asr/transcribe-client.h"
#include "vad-processing.h"
#endif
#include "plugin-support.h"
#include "model-utils/model-downloader.h"
#include "model-utils/model-find-utils.h"

void update_whisper_model(struct transcription_filter_data *gf, bool force_whisper_restart)
{
	if (gf->context == nullptr) {
		obs_log(LOG_ERROR, "obs_source_t context is null");
		return;
	}

	obs_data_t *s = obs_source_get_settings(gf->context);
	if (s == nullptr) {
		obs_log(LOG_ERROR, "obs_data_t settings is null");
		return;
	}

	#ifdef ENABLE_TRANSCRIBE_CPP
	const std::string backend = obs_data_get_string(s, "asr_backend");
	if (backend == "transcribe_cpp") {
		const auto config = localvocal::asr::read_transcribe_settings(s);
#ifdef LOCALVOCAL_MANAGED_ASR
		const auto managed = localvocal::asr::read_managed_options(s, "transcribe_cpp");
		const bool valid = managed.enabled ?
			localvocal::asr::valid_managed_options(managed) &&
			localvocal::asr::valid_transcribe_language(config.language) &&
			config.timeout_ms >= 1000 && config.timeout_ms <= 10000 :
			config.valid();
#else
		const bool valid = config.valid();
#endif
		const bool unsupported = obs_data_get_bool(s, "whisper_translate") ||
			(obs_data_get_bool(s, "translate") &&
			 std::string(obs_data_get_string(s, "translate_model")) == "whisper-based-translation");
		const float vad_threshold = static_cast<float>(obs_data_get_double(s, "vad_threshold"));
		obs_data_release(s);
		if (valid && !unsupported && gf->transcribe_running.load()) {
#ifdef LOCALVOCAL_MANAGED_ASR
			// The port/model token are owned by the recognition worker. Compare
			// only immutable settings when it owns a managed service.
			if (managed.enabled && gf->transcribe_managed_options == managed &&
			    gf->transcribe_config.language == config.language &&
			    gf->transcribe_config.timeout_ms == config.timeout_ms)
				return;
			if (!managed.enabled && !gf->transcribe_managed_options.enabled &&
			    gf->transcribe_config == config)
				return;
#else
			if (gf->transcribe_config == config)
				return;
#endif
		}
		gf->model_callbacks->cancel(0);
		shutdown_whisper_thread(gf);
		gf->whisper_model_file_currently_loaded.clear();
		if (!valid || unsupported) {
			obs_log(LOG_ERROR, "transcribe.cpp ASR settings invalid; use Korean/English, local token file, model ID, valid port, and disable Whisper-native translation");
			return;
		}
		char *vad_path = obs_module_file("models/silero-vad/silero_vad.onnx");
		if (!vad_path) {
			obs_log(LOG_ERROR, "transcribe.cpp ASR: cannot find Silero VAD");
			return;
		}
		try {
			const std::string path(vad_path);
			bfree(vad_path);
			vad_path = nullptr;
			initialize_vad(gf, path.c_str());
			gf->vad->set_threshold(vad_threshold);
			{
				std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
				discard_audio_input_locked(gf);
			}
			gf->transcribe_config = config;
#ifdef LOCALVOCAL_MANAGED_ASR
			gf->transcribe_managed_options = managed;
			gf->transcribe_service_ready = !managed.enabled;
#endif
			gf->transcribe_muted = false;
			gf->transcribe_retry_after = {};
			gf->transcribe_request_id = 0;
			gf->transcribe_running = true;
			gf->whisper_thread = std::thread(whisper_loop, gf);
			obs_log(LOG_INFO, "transcribe.cpp ASR enabled: VAD-segmented, model_id=%s language=%s port=%d",
				config.model.c_str(), config.language.c_str(), config.port);
		} catch (...) {
			if (vad_path)
				bfree(vad_path);
			gf->transcribe_running = false;
			obs_log(LOG_ERROR, "Cannot start transcribe.cpp ASR worker");
		}
		return;
	}
	if (!backend.empty() && backend != "whisper") {
		obs_data_release(s);
		gf->model_callbacks->cancel(0);
		shutdown_whisper_thread(gf);
		obs_log(LOG_ERROR, "Unsupported ASR backend; no automatic fallback");
		return;
	}
	if (gf->transcribe_running.load()) {
		shutdown_whisper_thread(gf);
		gf->whisper_model_file_currently_loaded.clear();
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		discard_audio_input_locked(gf);
	}
	#endif

	// Get settings from context
	std::string new_model_path = obs_data_get_string(s, "whisper_model_path") != nullptr
					     ? obs_data_get_string(s, "whisper_model_path")
					     : "";
	std::string external_model_file_path =
		obs_data_get_string(s, "whisper_model_path_external") != nullptr
			? obs_data_get_string(s, "whisper_model_path_external")
			: "";
	const bool new_dtw_timestamps = obs_data_get_bool(s, "dtw_token_timestamps");
	force_whisper_restart = force_whisper_restart ||
				new_dtw_timestamps != gf->enable_token_ts_dtw;
	gf->enable_token_ts_dtw = new_dtw_timestamps;
	obs_data_release(s);

	const auto lifetime = gf->model_callbacks;
	const auto session = lifetime->begin(0);

	// update the whisper model path

	const bool is_external_model = new_model_path.find("!!!external!!!") != std::string::npos;

	if (!is_external_model && new_model_path.empty()) {
		obs_log(LOG_WARNING, "Whisper model path is empty");
		return;
	}
	if (is_external_model && external_model_file_path.empty()) {
		obs_log(LOG_WARNING, "External model file path is empty");
		return;
	}

	char *silero_vad_model_file = obs_module_file("models/silero-vad/silero_vad.onnx");
	if (silero_vad_model_file == nullptr) {
		obs_log(LOG_ERROR, "Cannot find Silero VAD model file");
		return;
	}
	obs_log(gf->log_level, "Silero VAD model file: %s", silero_vad_model_file);
	std::string silero_vad_model_file_str = std::string(silero_vad_model_file);
	bfree(silero_vad_model_file);

	if (gf->whisper_model_path.empty() || gf->whisper_model_path != new_model_path ||
	    is_external_model) {

		if (gf->whisper_model_path != new_model_path) {
			// model path changed
			obs_log(gf->log_level, "model path changed from %s to %s",
				gf->whisper_model_path.c_str(), new_model_path.c_str());

			// check if this is loading the initial model or a switch
			gf->whisper_model_loaded_new = !gf->whisper_model_path.empty();
		}

		// check if the new model is external file
		if (!is_external_model) {
			// new model is not external file
			shutdown_whisper_thread(gf);

			if (models_info().count(new_model_path) == 0) {
				obs_log(LOG_WARNING, "Model '%s' does not exist",
					new_model_path.c_str());
				return;
			}

			const ModelInfo &model_info = models_info().at(new_model_path);

			// Loading an already installed model must be silent and offline.
			// Downloads are initiated *only* through Manage Models, not by
			// opening OBS or reopening a saved filter.
			const std::string path = find_model_bin_file(model_info);
			if (path.empty()) {
				obs_log(LOG_ERROR,
					"Whisper model '%s' is not installed. Open Filters > "
					"Transcription > Manage Models to download it.",
					new_model_path.c_str());
				return;
			}
			const auto bin_path = std::filesystem::u8path(path);
			std::error_code file_error;
			if (!std::filesystem::is_regular_file(bin_path, file_error) ||
			    std::filesystem::file_size(bin_path, file_error) == 0 ||
			    file_error) {
				obs_log(LOG_ERROR,
					"Whisper model '%s' is missing or empty; reinstall it "
					"using Manage Models.",
					new_model_path.c_str());
				return;
			}
			lifetime->run(session, [&](auto &owner) {
				owner.whisper_model_path = new_model_path;
				start_whisper_thread_with_path(
					&owner, path, silero_vad_model_file_str.c_str());
			});
		} else {
			// new model is external file, get file location from file property
			if (external_model_file_path.empty()) {
				obs_log(LOG_WARNING, "External model file path is empty");
			} else {
				// check if the external model file is not currently loaded
				if (gf->whisper_model_file_currently_loaded ==
					    external_model_file_path &&
				    !force_whisper_restart) {
					obs_log(LOG_INFO, "External model file is already loaded");
					return;
				} else {
					shutdown_whisper_thread(gf);
					gf->whisper_model_path = new_model_path;
					start_whisper_thread_with_path(
						gf, external_model_file_path,
						silero_vad_model_file_str.c_str());
				}
			}
		}
	} else {
		// model path did not change
		obs_log(gf->log_level, "Model path did not change: %s == %s",
			gf->whisper_model_path.c_str(), new_model_path.c_str());

		if (force_whisper_restart) {
			obs_log(gf->log_level, "Restarting whisper due to force restart flag");
			shutdown_whisper_thread(gf, false);
			start_whisper_thread_with_path(gf, gf->whisper_model_file_currently_loaded,
						       silero_vad_model_file_str.c_str());
		}
	}
}
