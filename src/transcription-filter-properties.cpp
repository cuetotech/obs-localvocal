
#include <obs.h>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/dstr.hpp>

#include "transcription-filter-data.h"
#include "transcription-filter.h"
#include "transcription-filter-utils.h"
#include "whisper-utils/whisper-language.h"
#include "whisper-utils/vad-processing.h"
#include "whisper-utils/whisper-params.h"
#include "model-utils/model-downloader-types.h"
#include "model-utils/installed-models.h"
#include "ui/model-library-dialog.h"
#include "translation/language_codes.h"
#include "translation/language-shortlist.h"
#include "translation/language-config.h"
#include "ui/language-library-dialog.h"
#include "translation/cloud-translation/openai-model-config.h"
#include "translation/cloud-translation/chat-compatible-config.h"
#include "ui/filter-replace-dialog.h"
#include "ui/filter-replace-utils.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>
#include "whisper-utils/whisper-utils.h"

bool translation_options_callback(obs_properties_t *props, obs_property_t *property,
				  obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	// Show/Hide the translation group
	const bool translate_enabled = obs_data_get_bool(settings, "translate");
	const bool is_advanced = obs_data_get_int(settings, "advanced_settings_mode") == 1;
	for (const auto &prop :
	     {"translate_target_language", "translate_model", "translate_output"}) {
		obs_property_set_visible(obs_properties_get(props, prop), translate_enabled);
	}
	for (const auto &prop :
	     {"translate_add_context", "translate_input_tokenization_style",
	      "translation_sampling_temperature", "translation_repetition_penalty",
	      "translation_beam_size", "translation_max_decoding_length",
	      "translation_no_repeat_ngram_size", "translation_max_input_length",
	      "translate_only_full_sentences"}) {
		obs_property_set_visible(obs_properties_get(props, prop),
					 translate_enabled && is_advanced);
	}
	const bool is_external =
		(strcmp(obs_data_get_string(settings, "translate_model"), "!!!external!!!") == 0);
	const bool is_ct2 = strcmp(obs_data_get_string(settings, "translate_model"),
		"whisper-based-translation") != 0;
	for (const auto *name : {"translation_device", "translation_cuda_index", "translation_cpu_threads"})
		obs_property_set_visible(obs_properties_get(props, name), translate_enabled && is_ct2);
	obs_property_set_visible(obs_properties_get(props, "translation_model_path_external"),
				 is_external && translate_enabled);
	return true;
}

// Walk the actual property tree so stale catalog entries never leave a key visible.
static void set_chat_visibility(obs_properties_t *props, bool visible,
				const localvocal::ChatProfile *profile)
{
	if (!props)
		return;
	for (auto *p = obs_properties_first(props); p;) {
		if (obs_property_get_type(p) == OBS_PROPERTY_GROUP) {
			set_chat_visibility(obs_property_group_content(p), visible, profile);
		} else {
			const std::string name = obs_property_name(p);
			if (name.rfind("translate_cloud_chat_", 0) == 0) {
				const bool specific = name.rfind("translate_cloud_chat_model_", 0) == 0 ||
					name.rfind("translate_cloud_chat_key_", 0) == 0 ||
					name.rfind("translate_cloud_chat_endpoint_", 0) == 0;
				const bool belongs = profile &&
					(name == localvocal::chat_model_setting(*profile) ||
					 name == localvocal::chat_key_setting(*profile) ||
					 name == localvocal::chat_endpoint_setting(*profile));
				obs_property_set_visible(p, visible && (!specific || belongs));
			}
		}
		if (!obs_property_next(&p))
			break;
	}
}

static void update_chat_visibility(obs_properties_t *props, obs_data_t *s)
{
	const bool visible = obs_data_get_bool(s, "translate_cloud") &&
		std::string(obs_data_get_string(s, "translate_cloud_provider")) == "compatible";
	if (!visible) {
		set_chat_visibility(props, false, nullptr);
		return;
	}
	const auto catalog = localvocal::read_chat_catalog();
	set_chat_visibility(props, true, localvocal::find_chat_profile(
		catalog, obs_data_get_string(s, "translate_cloud_chat_profile")));
}

static bool chat_profile_changed(obs_properties_t *props, obs_property_t *, obs_data_t *s)
{
	update_chat_visibility(props, s);
	return true;
}

bool translation_cloud_provider_selection_callback(obs_properties_t *props, obs_property_t *p,
						   obs_data_t *s)
{
	UNUSED_PARAMETER(p);
	const char *provider = obs_data_get_string(s, "translate_cloud_provider");
	const bool openai = strcmp(provider, "openai") == 0;
	for (const auto &name : {"translate_cloud_openai_model",
				 "translate_cloud_openai_catalog_info",
				 "translate_cloud_openai_context",
				 "translate_cloud_openai_sermon_context_card",
				 "translate_cloud_openai_sermon_card_help",
				 "translate_cloud_openai_store_response",
				 "translate_cloud_openai_reasoning_effort",
				 "translate_cloud_openai_budget_usd"})
		obs_property_set_visible(obs_properties_get(props, name), openai);
	// Dedicated keys stay in separate OBS settings while switching providers.
	const bool google = strcmp(provider, "google") == 0;
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_google_api_key"),
				 google);
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_openai_api_key"),
				 openai);
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_api_key"),
				 !google && !openai && strcmp(provider, "api") != 0 &&
				 strcmp(provider, "compatible") != 0);
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_deepl_free"),
				 strcmp(provider, "deepl") == 0);
	// show the secret key input for the papago provider only
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_secret_key"),
				 strcmp(provider, "papago") == 0);
	// show the region input for the azure provider only
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_region"),
				 strcmp(provider, "azure") == 0);
	// show the endpoint and body input for the custom provider only
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_endpoint"),
				 strcmp(provider, "api") == 0);
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_body"),
				 strcmp(provider, "api") == 0);
	// show the response json path input for the custom provider only
	obs_property_set_visible(obs_properties_get(props, "translate_cloud_response_json_path"),
				 strcmp(provider, "api") == 0);
	update_chat_visibility(props, s);
	return true;
}

bool translation_cloud_options_callback(obs_properties_t *props, obs_property_t *property,
					obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	// Show/Hide the cloud translation group options
	const bool translate_enabled = obs_data_get_bool(settings, "translate_cloud");
	for (const auto &prop :
	     {"translate_cloud_provider", "translate_cloud_target_language",
	      "translate_cloud_output", "translate_cloud_api_key",
	      "translate_cloud_google_api_key", "translate_cloud_openai_api_key",
	      "translate_cloud_only_full_sentences", "translate_cloud_secret_key",
	      "translate_cloud_deepl_free", "translate_cloud_region", "translate_cloud_endpoint",
	      "translate_cloud_body", "translate_cloud_response_json_path",
	      "translate_cloud_openai_model", "translate_cloud_openai_catalog_info",
	      "translate_cloud_openai_context",
	      "translate_cloud_openai_sermon_context_card",
	      "translate_cloud_openai_sermon_card_help",
	      "translate_cloud_openai_store_response", "translate_cloud_openai_reasoning_effort",
	      "translate_cloud_openai_budget_usd"}) {
		obs_property_set_visible(obs_properties_get(props, prop), translate_enabled);
	}
	if (translate_enabled) {
		translation_cloud_provider_selection_callback(props, NULL, settings);
	} else {
		update_chat_visibility(props, settings);
	}
	return true;
}

#if defined(LOCALVOCAL_NEMO_ASR) || defined(ENABLE_TRANSCRIBE_CPP)
static bool asr_backend_visibility(obs_properties_t *, obs_property_t *, obs_data_t *);
#endif
bool advanced_settings_callback(obs_properties_t *props, obs_property_t *property,
				obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	// If advanced settings is enabled, show the advanced settings group
	const bool show_hide = obs_data_get_int(settings, "advanced_settings_mode") == 1;
	for (const std::string &prop_name :
	     {"whisper_params_group", "buffered_output_group", "log_group", "advanced_group",
	      "file_output_enable", "partial_group"}) {
		obs_property_set_visible(obs_properties_get(props, prop_name.c_str()), show_hide);
	}
	translation_options_callback(props, NULL, settings);
	translation_cloud_options_callback(props, NULL, settings);
#if defined(LOCALVOCAL_NEMO_ASR) || defined(ENABLE_TRANSCRIBE_CPP)
	asr_backend_visibility(props, nullptr, settings);
#endif
	return true;
}

bool file_output_select_changed(obs_properties_t *props, obs_property_t *property,
				obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	// Show or hide the output filename selection input
	const bool show_hide = obs_data_get_bool(settings, "file_output_enable");
	for (const std::string &prop_name :
	     {"subtitle_output_filename", "subtitle_save_srt", "truncate_output_file",
	      "only_while_recording", "rename_file_to_match_recording", "file_output_info"}) {
		obs_property_set_visible(obs_properties_get(props, prop_name.c_str()), show_hide);
	}
	return true;
}

bool external_model_file_selection(void *data_, obs_properties_t *props, obs_property_t *property,
				   obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	struct transcription_filter_data *gf_ =
		static_cast<struct transcription_filter_data *>(data_);
	// If the selected model is the external model, show the external model file selection
	// input
	const char *new_model_path_cstr =
		obs_data_get_string(settings, "whisper_model_path") != nullptr
			? obs_data_get_string(settings, "whisper_model_path")
			: "";
	const std::string new_model_path = new_model_path_cstr;
	const bool is_external = (new_model_path.find("!!!external!!!") != std::string::npos);
	if (is_external) {
		obs_property_set_visible(obs_properties_get(props, "whisper_model_path_external"),
					 true);
	} else {
		obs_property_set_visible(obs_properties_get(props, "whisper_model_path_external"),
					 false);
	}

	// check if this is a new model selection
	if (gf_->whisper_model_loaded_new) {
		// if the model is english-only -> hide all the languages but english
		const bool is_english_only_internal =
			(new_model_path.find("English") != std::string::npos) && !is_external;
		// clear the language selection list ("whisper_language_select")
		obs_property_t *prop_lang = obs_properties_get(props, "whisper_language_select");
		obs_property_list_clear(prop_lang);
		if (is_english_only_internal) {
			// add only the english language
			obs_property_list_add_string(prop_lang, "English", "en");
			// set the language to english
			obs_data_set_string(settings, "whisper_language_select", "en");
		} else {
			obs_property_list_add_string(prop_lang, "Auto detect", "auto");
			for (const auto &language : localvocal::visible_languages())
				obs_property_list_add_string(prop_lang, language.name.c_str(),
							     language.code.c_str());
			const std::string current = obs_data_get_string(settings,
							     "whisper_language_select");
			const auto visible = localvocal::visible_languages();
			const bool allowed =
				current == "auto" ||
				std::any_of(visible.begin(), visible.end(), [&current](const auto &item) {
					return item.code == current;
				});
			if (!allowed)
				obs_data_set_string(settings, "whisper_language_select", "auto");
		}
		gf_->whisper_model_loaded_new = false;
	}
	return true;
}

bool translation_external_model_selection(obs_properties_t *props, obs_property_t *property,
					  obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	// If the selected model is the external model, show the external model file selection
	// input
	const char *new_model_path = obs_data_get_string(settings, "translate_model");
	const bool is_external = (strcmp(new_model_path, "!!!external!!!") == 0);
	const bool is_whisper = (strcmp(new_model_path, "whisper-based-translation") == 0);
	const bool is_advanced = obs_data_get_int(settings, "advanced_settings_mode") == 1;
	obs_property_set_visible(obs_properties_get(props, "translation_model_path_external"),
				 is_external);
	obs_property_set_visible(obs_properties_get(props, "translate_add_context"),
				 !is_whisper && is_advanced);
	obs_property_set_visible(obs_properties_get(props, "translate_input_tokenization_style"),
				 !is_whisper && is_advanced);
	obs_property_set_visible(obs_properties_get(props, "translate_output"), !is_whisper);
	for (const auto *name : {"translation_device", "translation_cuda_index", "translation_cpu_threads"})
		obs_property_set_visible(obs_properties_get(props, name),
			obs_data_get_bool(settings, "translate") && !is_whisper);
	return true;
}

void add_transcription_group_properties(obs_properties_t *ppts,
					struct transcription_filter_data *gf)
{
	// add "Transcription" group
	obs_properties_t *transcription_group = obs_properties_create();
	obs_properties_add_group(ppts, "transcription_group", MT_("transcription_group"),
				 OBS_GROUP_NORMAL, transcription_group);


	// Only locally installed Whisper models belong in the live selector.
	// The offline, searchable catalog is accessed through Manage Models.
	obs_property_t *whisper_models_list = obs_properties_add_list(
		transcription_group, "whisper_model_path", MT_("whisper_model"),
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	int installed_models = 0;
	for (const auto &model :
	     get_sorted_models_info(std::optional<ModelType>{MODEL_TYPE_TRANSCRIPTION})) {
		if (!localvocal::model_installed_locally(model))
			continue;
		obs_property_list_add_string(whisper_models_list, model.friendly_name.c_str(),
					     model.friendly_name.c_str());
		++installed_models;
	}
	// Preserve legacy external-file selections without adding an import
	// placeholder to every user's dropdown.
	obs_data_t *current = gf && gf->context ? obs_source_get_settings(gf->context) : nullptr;
	if (current) {
		const std::string saved = obs_data_get_string(current, "whisper_model_path");
		if (saved == "!!!external!!!")
			obs_property_list_add_string(whisper_models_list,
						     "External model (selected local file)",
						     "!!!external!!!");
		obs_data_release(current);
	}
	if (installed_models == 0)
		obs_properties_add_text(transcription_group, "no_installed_models",
					"No installed Whisper models detected. "
					"Use Manage Models to download one before starting transcription.",
					OBS_TEXT_INFO);
	obs_properties_add_button2(
		transcription_group, "manage_whisper_models",
		"Manage Models (search / download)",
		[](obs_properties_t *props, obs_property_t *, void *data_) {
			open_localvocal_model_library(
				(QWidget *)obs_frontend_get_main_window(), MODEL_TYPE_TRANSCRIPTION);
			obs_property_t *selector = obs_properties_get(props, "whisper_model_path");
			if (selector) {
				obs_property_list_clear(selector);
				for (const auto &model : get_sorted_models_info(
					     std::optional<ModelType>{MODEL_TYPE_TRANSCRIPTION}))
					if (localvocal::model_installed_locally(model))
						obs_property_list_add_string(
							selector, model.friendly_name.c_str(),
							model.friendly_name.c_str());
				// Preserve the operator's pre-existing external .bin selection.
				auto *filter = static_cast<transcription_filter_data *>(data_);
				obs_data_t *saved = filter && filter->context
							  ? obs_source_get_settings(filter->context)
							  : nullptr;
				if (saved) {
					const std::string current =
						obs_data_get_string(saved, "whisper_model_path");
					if (current == "!!!external!!!")
						obs_property_list_add_string(
							selector, "External model (selected local file)",
							"!!!external!!!");
					obs_data_release(saved);
				}
			}
			return true;
		},
		gf);

	// Add a file selection input to select an external model file
	obs_properties_add_path(transcription_group, "whisper_model_path_external",
				MT_("external_model_file"), OBS_PATH_FILE, "Model (*.bin)", NULL);
	// Hide the external model file selection input
	obs_property_set_visible(obs_properties_get(ppts, "whisper_model_path_external"), false);

	// Add a callback to the model list to handle the external model file selection
	obs_property_set_modified_callback2(whisper_models_list, external_model_file_selection, gf);
}

void add_translation_cloud_group_properties(obs_properties_t *ppts)
{
	// add translation cloud group
	obs_properties_t *translation_cloud_group = obs_properties_create();
	obs_property_t *translation_cloud_group_prop =
		obs_properties_add_group(ppts, "translate_cloud", MT_("translate_cloud"),
					 OBS_GROUP_CHECKABLE, translation_cloud_group);

	obs_property_set_modified_callback(translation_cloud_group_prop,
					   translation_cloud_options_callback);

	// add explaination text
	obs_properties_add_text(translation_cloud_group, "translate_cloud_explaination",
				MT_("translate_cloud_explaination"), OBS_TEXT_INFO);

	// add cloud translation service provider selection
	obs_property_t *prop_translate_cloud_provider = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_provider",
		MT_("translate_cloud_provider"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	// Populate the dropdown with the cloud translation service providers
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("Google-Cloud-Translation"),
				     "google");
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("Microsoft-Translator"),
				     "azure");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Amazon-Translate"),
	// 			     "amazon-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("IBM-Watson-Translate"),
	// 			     "ibm-watson-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Yandex-Translate"),
	// 			     "yandex-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Baidu-Translate"),
	// 			     "baidu-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Tencent-Translate"),
	// 			     "tencent-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Alibaba-Translate"),
	// 			     "alibaba-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Naver-Translate"),
	// 			     "naver-translate");
	// obs_property_list_add_string(prop_translate_cloud_provider, MT_("Kakao-Translate"),
	// 			     "kakao-translate");
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("Papago-Translate"),
				     "papago");
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("Deepl-Translate"),
				     "deepl");
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("OpenAI-Translate"),
				     "openai");
	obs_property_list_add_string(prop_translate_cloud_provider, "OpenAI-Compatible (Chat Completions)",
				     "compatible");
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("Claude-Translate"),
				     "claude");
	obs_property_list_add_string(prop_translate_cloud_provider, MT_("API-Translate"), "api");

	// add callback to show/hide the free API option for deepl
	obs_property_set_modified_callback(prop_translate_cloud_provider,
					   translation_cloud_provider_selection_callback);

	// Explicitly opt in to OpenAI. Changing these settings never changes Google defaults.
	// The model choices come from operator-editable JSON in the OBS profile.
	// A fixed-choice dropdown ensures only exact API model IDs are stored;
	// editable Qt combos can accidentally commit their human-readable labels.
	const auto model_catalog = localvocal::read_openai_model_catalog();
	obs_property_t *openai_model = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_openai_model", "OpenAI model",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	for (const auto &choice : model_catalog.models)
		obs_property_list_add_string(openai_model, choice.label.c_str(),
					     choice.id.c_str());
	if (!model_catalog.error.empty()) {
		obs_property_list_add_string(openai_model,
					     "MODEL LIST ERROR - fix openai-models.json",
					     "__catalog_error__");
		obs_log(LOG_WARNING, "OpenAI model catalog: %s", model_catalog.error.c_str());
	}
	const std::string catalog_hint =
		model_catalog.error.empty()
			? "Edit model IDs and labels in " + model_catalog.path +
				  " then reopen LocalVocal Filters. Pick a model your API key can access."
			: "OpenAI model list ERROR: " + model_catalog.error +
				  ". File: " + model_catalog.path;
	obs_properties_add_text(translation_cloud_group,
				"translate_cloud_openai_catalog_info",
				catalog_hint.c_str(), OBS_TEXT_INFO);
	obs_property_t *openai_context = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_openai_context",
		"Previous finalized source-language segments", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(openai_context, "Disabled (current sentence only)", 0);
	obs_property_list_add_int(openai_context, "Previous 2 segments", 2);
	obs_property_list_add_int(openai_context, "Previous 3 segments", 3);
	obs_properties_add_text(translation_cloud_group,
				"translate_cloud_openai_sermon_context_card",
				"Today's sermon context card (Korean + English terms; reference only)",
				OBS_TEXT_MULTILINE);
	obs_properties_add_text(translation_cloud_group, "translate_cloud_openai_sermon_card_help",
				"Paste the pastor-approved context card (~250-350 tokens). "
				"Background reference only, not spoken words. Up to 4096 UTF-8 bytes sent.",
				OBS_TEXT_INFO);
	obs_properties_add_bool(translation_cloud_group,
				"translate_cloud_openai_store_response",
				"Store OpenAI Responses for audit (default off; server retention)");
	obs_property_t *reasoning = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_openai_reasoning_effort",
		"OpenAI reasoning effort", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(reasoning, "None (current low-latency default)", "none");
	obs_property_list_add_string(reasoning, "Auto (omit parameter; for new models)", "auto");
	obs_property_list_add_string(reasoning, "Low", "low");
	obs_property_list_add_string(reasoning, "Medium", "medium");
	obs_property_list_add_string(reasoning, "High", "high");
	obs_properties_add_float_slider(translation_cloud_group,
		"translate_cloud_openai_budget_usd",
		"OpenAI estimated session limit (USD; 0 = unlimited)", 0.0, 40.0, 0.5);

	// Independent catalog and per-endpoint masked credentials. No network lookup.
	const auto chat_catalog = localvocal::read_chat_catalog();
	auto *chat_profile = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_chat_profile", "Compatible provider profile",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_modified_callback(chat_profile, chat_profile_changed);
	const std::string chat_help = chat_catalog.error.empty() ?
		"Edit profiles and model IDs in " + chat_catalog.path + " then reopen Filters and Apply." :
		chat_catalog.error + ". File: " + chat_catalog.path;
	obs_properties_add_text(translation_cloud_group, "translate_cloud_chat_catalog_info",
				chat_help.c_str(), OBS_TEXT_INFO);
	for (const auto &profile : chat_catalog.profiles) {
		obs_property_list_add_string(chat_profile, profile.label.c_str(), profile.id.c_str());
		obs_properties_add_text(translation_cloud_group,
			localvocal::chat_endpoint_setting(profile).c_str(), profile.endpoint.c_str(), OBS_TEXT_INFO);
		auto *model = obs_properties_add_list(translation_cloud_group,
			localvocal::chat_model_setting(profile).c_str(), "Compatible model",
			OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
		for (const auto &choice : profile.models)
			obs_property_list_add_string(model, choice.label.c_str(), choice.id.c_str());
		obs_properties_add_text(translation_cloud_group,
			localvocal::chat_key_setting(profile).c_str(),
			"Profile API key (separate; not encrypted in OBS)", OBS_TEXT_PASSWORD);
	}
	auto *chat_context = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_chat_context",
		"Previous finalized source-language segments", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(chat_context, "Disabled", 0);
	obs_property_list_add_int(chat_context, "Previous 1 segment", 1);
	obs_property_list_add_int(chat_context, "Previous 2 segments", 2);
	obs_property_list_add_int(chat_context, "Previous 3 segments", 3);
	obs_properties_add_text(translation_cloud_group, "translate_cloud_chat_sermon_card",
				"Today's sermon context card (reference only)", OBS_TEXT_MULTILINE);
	obs_properties_add_text(translation_cloud_group, "translate_cloud_chat_privacy_info",
		"Cloud text is sent to the selected endpoint; provider retention and billing apply. "
		"OpenAI Responses storage and budget settings do not apply to this provider.",
		OBS_TEXT_INFO);

	// add target language selection
	obs_property_t *prop_tgt = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_target_language", MT_("target_language"),
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	// Compact operator language list; preserve existing engine language mappings.
	for (const auto &language : localvocal::visible_languages())
		obs_property_list_add_string(prop_tgt, language.name.c_str(), language.code.c_str());
	// add option for routing the translation to an output source
	obs_property_t *prop_output = obs_properties_add_list(
		translation_cloud_group, "translate_cloud_output", MT_("translate_output"),
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop_output, "Write to captions output", "none");
	obs_enum_sources(add_sources_to_list, prop_output);

	// add boolean option for only full sentences
	obs_properties_add_bool(translation_cloud_group, "translate_cloud_only_full_sentences",
				MT_("translate_cloud_only_full_sentences"));

	// Keep provider credentials separate. OBS portable profiles still save
	// these values; the display masking does not encrypt the configuration.
	obs_properties_add_text(translation_cloud_group, "translate_cloud_google_api_key",
				"Google Cloud API key (saved separately)", OBS_TEXT_PASSWORD);
	obs_properties_add_text(translation_cloud_group, "translate_cloud_openai_api_key",
				"OpenAI API key (saved separately)", OBS_TEXT_PASSWORD);
	obs_properties_add_text(translation_cloud_group, "translate_cloud_api_key",
				"Other provider API key (legacy)", OBS_TEXT_PASSWORD);
	// add input for secret key
	obs_properties_add_text(translation_cloud_group, "translate_cloud_secret_key",
				MT_("translate_cloud_secret_key"), OBS_TEXT_PASSWORD);

	// add boolean option for free API from deepl
	obs_properties_add_bool(translation_cloud_group, "translate_cloud_deepl_free",
				MT_("translate_cloud_deepl_free"));

	// add translate_cloud_region for azure
	obs_properties_add_text(translation_cloud_group, "translate_cloud_region",
				MT_("translate_cloud_region"), OBS_TEXT_DEFAULT);

	// add input for API endpoint
	obs_properties_add_text(translation_cloud_group, "translate_cloud_endpoint",
				MT_("translate_cloud_endpoint"), OBS_TEXT_DEFAULT);
	// add input for API body
	obs_properties_add_text(translation_cloud_group, "translate_cloud_body",
				MT_("translate_cloud_body"), OBS_TEXT_MULTILINE);
	// add input for json response path
	obs_properties_add_text(translation_cloud_group, "translate_cloud_response_json_path",
				MT_("translate_cloud_response_json_path"), OBS_TEXT_DEFAULT);
}

void add_translation_group_properties(obs_properties_t *ppts)
{
	// add translation option group
	obs_properties_t *translation_group = obs_properties_create();
	obs_property_t *translation_group_prop = obs_properties_add_group(
		ppts, "translate", MT_("translate_local"), OBS_GROUP_CHECKABLE, translation_group);

	// add explaination text
	obs_properties_add_text(translation_group, "translate_explaination",
				MT_("translate_explaination"), OBS_TEXT_INFO);

	// add translation model selection
	obs_property_t *prop_translate_model = obs_properties_add_list(
		translation_group, "translate_model", MT_("translate_model"), OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_STRING);
	// Keep this selector limited to built-in and downloaded local models.
	obs_property_list_add_string(prop_translate_model, MT_("Whisper-Based-Translation"),
				     "whisper-based-translation");
	for (const auto &model_info : models_info()) {
		if (model_info.second.type == MODEL_TYPE_TRANSLATION &&
		    localvocal::model_installed_locally(model_info.second))
			obs_property_list_add_string(prop_translate_model, model_info.first.c_str(),
						     model_info.first.c_str());
	}
	// Retain the legacy external folder route, which never downloads anything.
	obs_property_list_add_string(prop_translate_model, MT_("load_external_model"),
				     "!!!external!!!");
	obs_properties_add_button2(
		translation_group, "manage_translation_models",
		"Manage Models (search / download)",
		[](obs_properties_t *props, obs_property_t *, void *) {
			open_localvocal_model_library(
				(QWidget *)obs_frontend_get_main_window(), MODEL_TYPE_TRANSLATION);
			auto *selector = obs_properties_get(props, "translate_model");
			if (selector) {
				obs_property_list_clear(selector);
				obs_property_list_add_string(
					selector, MT_("Whisper-Based-Translation"),
					"whisper-based-translation");
				for (const auto &entry : models_info()) {
					if (entry.second.type == MODEL_TYPE_TRANSLATION &&
					    localvocal::model_installed_locally(entry.second))
						obs_property_list_add_string(
							selector, entry.first.c_str(), entry.first.c_str());
				}
				obs_property_list_add_string(selector,
							     MT_("load_external_model"), "!!!external!!!");
			}
			return true;
		}, nullptr);
	// add callback to handle the external model file selection
	obs_properties_add_path(translation_group, "translation_model_path_external",
				MT_("external_model_folder"), OBS_PATH_DIRECTORY,
				"CT2 Model folder", NULL);
	// Hide the external model file selection input
	obs_property_set_visible(obs_properties_get(ppts, "translation_model_path_external"),
				 false);
	// Add a callback to the model list to handle the external model file selection
	obs_property_set_modified_callback(prop_translate_model,
					   translation_external_model_selection);
	// add target language selection
	auto *translation_device = obs_properties_add_list(translation_group, "translation_device",
		"CTranslate2 device", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(translation_device, "Build default (legacy)", -1);
	obs_property_list_add_int(translation_device, "CPU", 0);
	obs_property_list_add_int(translation_device, "CUDA", 1);
	obs_properties_add_int(translation_group, "translation_cuda_index",
		"CTranslate2 CUDA device index (CUDA only)", 0, 15, 1);
	obs_properties_add_int(translation_group, "translation_cpu_threads",
		"CTranslate2 CPU threads (0 = runtime default)", 0, 64, 1);
	obs_property_t *prop_tgt = obs_properties_add_list(
		translation_group, "translate_target_language", MT_("target_language"),
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

	// add slider for number of context lines to add to the translation
	obs_properties_add_int_slider(translation_group, "translate_add_context",
				      MT_("translate_add_context"), 0, 5, 1);
	obs_properties_add_bool(translation_group, "translate_only_full_sentences",
				MT_("translate_only_full_sentences"));

	for (const auto &language : localvocal::visible_languages())
		obs_property_list_add_string(prop_tgt, language.name.c_str(), language.local_code.c_str());
	// add option for routing the translation to an output source
	obs_property_t *prop_output = obs_properties_add_list(translation_group, "translate_output",
							      MT_("translate_output"),
							      OBS_COMBO_TYPE_LIST,
							      OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(prop_output, "Write to captions output", "none");
	obs_enum_sources(add_sources_to_list, prop_output);

	// add callback to enable/disable translation group
	obs_property_set_modified_callback(translation_group_prop, translation_options_callback);
	// add tokenization style options
	obs_property_t *prop_token_style =
		obs_properties_add_list(translation_group, "translate_input_tokenization_style",
					MT_("translate_input_tokenization_style"),
					OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(prop_token_style, "M2M100 Tokens", INPUT_TOKENIZAION_M2M100);
	obs_property_list_add_int(prop_token_style, "T5 Tokens", INPUT_TOKENIZAION_T5);

	// add translation options: beam_size, max_decoding_length, repetition_penalty, no_repeat_ngram_size, max_input_length, sampling_temperature
	obs_properties_add_float_slider(translation_group, "translation_sampling_temperature",
					MT_("translation_sampling_temperature"), 0.0, 1.0, 0.05);
	obs_properties_add_float_slider(translation_group, "translation_repetition_penalty",
					MT_("translation_repetition_penalty"), 1.0, 5.0, 0.25);
	obs_properties_add_int_slider(translation_group, "translation_beam_size",
				      MT_("translation_beam_size"), 1, 10, 1);
	obs_properties_add_int_slider(translation_group, "translation_max_decoding_length",
				      MT_("translation_max_decoding_length"), 1, 100, 5);
	obs_properties_add_int_slider(translation_group, "translation_max_input_length",
				      MT_("translation_max_input_length"), 1, 100, 5);
	obs_properties_add_int_slider(translation_group, "translation_no_repeat_ngram_size",
				      MT_("translation_no_repeat_ngram_size"), 1, 10, 1);
}

#ifdef ENABLE_WEBVTT
void add_webvtt_group_properties(obs_properties_t *ppts)
{
	auto webvtt_group = obs_properties_create();
	obs_properties_add_group(ppts, "webvtt_enable", MT_("webvtt_group"), OBS_GROUP_CHECKABLE,
				 webvtt_group);

	obs_properties_add_bool(webvtt_group, "webvtt_caption_to_stream",
				MT_("webvtt_caption_to_stream"));
	obs_properties_add_bool(webvtt_group, "webvtt_caption_to_recording",
				MT_("webvtt_caption_to_recording"));

	obs_properties_add_int_slider(webvtt_group, "webvtt_latency_to_video_in_msecs",
				      MT_("webvtt_latency_to_video_in_msecs"), 0,
				      std::numeric_limits<uint16_t>::max(), 1);
	obs_properties_add_int_slider(webvtt_group, "webvtt_send_frequency_hz",
				      MT_("webvtt_send_frequency_hz"), 1,
				      std::numeric_limits<uint8_t>::max(), 1);

	DStr num_buffer, name_buffer, description_buffer;
	for (size_t i = 0; i < MAX_WEBVTT_TRACKS; i++) {
		dstr_printf(num_buffer, "%zu", i + 1);
		dstr_printf(name_buffer, "webvtt_language_%zu", i);
		dstr_copy(description_buffer, MT_("webvtt_language_description"));
		dstr_replace(description_buffer, "$1", num_buffer->array);
		obs_property_t *language_select = obs_properties_add_list(
			webvtt_group, name_buffer->array, description_buffer->array,
			OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
		obs_property_list_add_string(language_select, "None", "");
		for (const auto &language : localvocal::visible_languages())
			obs_property_list_add_string(language_select, language.name.c_str(),
						     language.code.c_str());
	}
}
#endif

void add_file_output_group_properties(obs_properties_t *ppts)
{
	// create a file output group
	obs_properties_t *file_output_group = obs_properties_create();
	// add a checkbox group for file output
	obs_property_t *file_output_group_prop =
		obs_properties_add_group(ppts, "file_output_enable", MT_("file_output_group"),
					 OBS_GROUP_CHECKABLE, file_output_group);

	obs_properties_add_path(file_output_group, "subtitle_output_filename",
				MT_("output_filename"), OBS_PATH_FILE_SAVE, "Text (*.txt)", NULL);
	// add info text about the file output
	obs_properties_add_text(file_output_group, "file_output_info", MT_("file_output_info"),
				OBS_TEXT_INFO);
	obs_properties_add_bool(file_output_group, "subtitle_save_srt", MT_("save_srt"));
	obs_properties_add_bool(file_output_group, "truncate_output_file",
				MT_("truncate_output_file"));
	obs_properties_add_bool(file_output_group, "only_while_recording",
				MT_("only_while_recording"));
	obs_properties_add_bool(file_output_group, "rename_file_to_match_recording",
				MT_("rename_file_to_match_recording"));
	obs_property_set_modified_callback(file_output_group_prop, file_output_select_changed);
}

void add_buffered_output_group_properties(obs_properties_t *ppts)
{
	// add buffered output options group
	obs_properties_t *buffered_output_group = obs_properties_create();
	obs_properties_add_group(ppts, "buffered_output_group", MT_("buffered_output_parameters"),
				 OBS_GROUP_NORMAL, buffered_output_group);
	obs_properties_add_bool(buffered_output_group, "buffered_output", MT_("buffered_output"));
	// add buffer "type" character or word
	obs_property_t *buffer_type_list = obs_properties_add_list(
		buffered_output_group, "buffer_output_type", MT_("buffer_output_type"),
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(buffer_type_list, "Character", SEGMENTATION_TOKEN);
	obs_property_list_add_int(buffer_type_list, "Word", SEGMENTATION_WORD);
	obs_property_list_add_int(buffer_type_list, "Sentence", SEGMENTATION_SENTENCE);
	// add callback to the segmentation selection to set default values
	obs_property_set_modified_callback(buffer_type_list, [](obs_properties_t *props,
								obs_property_t *property,
								obs_data_t *settings) {
		UNUSED_PARAMETER(property);
		UNUSED_PARAMETER(props);
		const int segmentation_type = (int)obs_data_get_int(settings, "buffer_output_type");
		// set default values for the number of lines and characters per line
		switch (segmentation_type) {
		case SEGMENTATION_TOKEN:
			obs_data_set_int(settings, "buffer_num_lines", 2);
			obs_data_set_int(settings, "buffer_num_chars_per_line", 30);
			break;
		case SEGMENTATION_WORD:
			obs_data_set_int(settings, "buffer_num_lines", 2);
			obs_data_set_int(settings, "buffer_num_chars_per_line", 10);
			break;
		case SEGMENTATION_SENTENCE:
			obs_data_set_int(settings, "buffer_num_lines", 2);
			obs_data_set_int(settings, "buffer_num_chars_per_line", 2);
			break;
		}
		return true;
	});
	// add buffer lines parameter
	obs_properties_add_int_slider(buffered_output_group, "buffer_num_lines",
				      MT_("buffer_num_lines"), 1, 5, 1);
	// add buffer number of characters per line parameter
	obs_properties_add_int_slider(buffered_output_group, "buffer_num_chars_per_line",
				      MT_("buffer_num_chars_per_line"), 1, 100, 1);
}

void add_advanced_group_properties(obs_properties_t *ppts, struct transcription_filter_data *gf)
{
	// add a group for advanced configuration
	obs_properties_t *advanced_config_group = obs_properties_create();
	obs_properties_add_group(ppts, "advanced_group", MT_("advanced_group"), OBS_GROUP_NORMAL,
				 advanced_config_group);

	obs_properties_add_bool(advanced_config_group, "caption_to_stream",
				MT_("caption_to_stream"));

	obs_properties_add_int_slider(advanced_config_group, "min_sub_duration",
				      MT_("min_sub_duration"), 1000, 5000, 50);
	obs_properties_add_int_slider(advanced_config_group, "max_sub_duration",
				      MT_("max_sub_duration"), 1000, 5000, 50);
	obs_properties_add_float_slider(advanced_config_group, "sentence_psum_accept_thresh",
					MT_("sentence_psum_accept_thresh"), 0.0, 1.0, 0.05);

	obs_properties_add_bool(advanced_config_group, "process_while_muted",
				MT_("process_while_muted"));

	// add selection for Active VAD vs Hybrid VAD
	obs_property_t *vad_mode_list =
		obs_properties_add_list(advanced_config_group, "vad_mode", MT_("vad_mode"),
					OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(vad_mode_list, MT_("No_VAD"), VAD_MODE_DISABLED);
	obs_property_list_add_int(vad_mode_list, MT_("Active_VAD"), VAD_MODE_ACTIVE);
	obs_property_list_add_int(vad_mode_list, MT_("Hybrid_VAD"), VAD_MODE_HYBRID);
	// add vad threshold slider
	obs_properties_add_float_slider(advanced_config_group, "vad_threshold",
					MT_("vad_threshold"), 0.0, 1.0, 0.05);
	// add duration filter threshold slider
	obs_properties_add_float_slider(advanced_config_group, "duration_filter_threshold",
					MT_("duration_filter_threshold"), 0.1, 3.0, 0.05);
	// add segment duration slider
	obs_properties_add_int_slider(advanced_config_group, "segment_duration",
				      MT_("segment_duration"), 3000, 15000, 100);

	// add button to open filter and replace UI dialog
	obs_properties_add_button2(
		advanced_config_group, "open_filter_ui", MT_("open_filter_ui"),
		[](obs_properties_t *props, obs_property_t *property, void *data_) {
			UNUSED_PARAMETER(props);
			UNUSED_PARAMETER(property);
			struct transcription_filter_data *gf_ =
				static_cast<struct transcription_filter_data *>(data_);
			FilterReplaceDialog *filter_replace_dialog = new FilterReplaceDialog(
				(QWidget *)obs_frontend_get_main_window(), gf_);
			filter_replace_dialog->exec();
			// store the filter data on the source settings
			obs_data_t *settings = obs_source_get_settings(gf_->context);
			// serialize the filter data
			const std::string filter_data =
				serialize_filter_words_replace(gf_->filter_words_replace);
			obs_data_set_string(settings, "filter_words_replace", filter_data.c_str());
			obs_data_release(settings);
			return true;
		},
		gf);
}

void add_logging_group_properties(obs_properties_t *ppts)
{
	// add a group for Logging options
	obs_properties_t *log_group = obs_properties_create();
	obs_properties_add_group(ppts, "log_group", MT_("log_group"), OBS_GROUP_NORMAL, log_group);

	obs_properties_add_bool(log_group, "log_words", MT_("log_words"));
	obs_property_t *list = obs_properties_add_list(log_group, "log_level", MT_("log_level"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(list, "DEBUG (Won't show)", LOG_DEBUG);
	obs_property_list_add_int(list, "INFO", LOG_INFO);
	obs_property_list_add_int(list, "WARNING", LOG_WARNING);
}

void add_general_group_properties(obs_properties_t *ppts)
{
	// add "General" group
	obs_properties_t *general_group = obs_properties_create();
	obs_properties_add_group(ppts, "general_group", MT_("general_group"), OBS_GROUP_NORMAL,
				 general_group);

	obs_property_t *subs_output =
		obs_properties_add_list(general_group, "subtitle_sources", MT_("subtitle_sources"),
					OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	// Add "none" option
	obs_property_list_add_string(subs_output, MT_("none_no_output"), "none");
	// Add text sources
	obs_enum_sources(add_sources_to_list, subs_output);

	// Add language selector
	obs_property_t *whisper_language_select_list =
		obs_properties_add_list(general_group, "whisper_language_select", MT_("language"),
					OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(whisper_language_select_list, "Auto detect", "auto");
	for (const auto &language : localvocal::visible_languages())
		obs_property_list_add_string(whisper_language_select_list, language.name.c_str(),
					     language.code.c_str());
	obs_properties_add_button2(
		general_group, "manage_languages", "Manage Languages (search / show)",
		[](obs_properties_t *props, obs_property_t *, void *) {
			open_localvocal_language_library(
				(QWidget *)obs_frontend_get_main_window());
			auto *selector = obs_properties_get(props, "whisper_language_select");
			if (selector) {
				obs_property_list_clear(selector);
				obs_property_list_add_string(selector, "Auto detect", "auto");
				for (const auto &language : localvocal::visible_languages())
					obs_property_list_add_string(
						selector, language.name.c_str(), language.code.c_str());
			}
			return true;
		}, nullptr);
}

void add_partial_group_properties(obs_properties_t *ppts)
{
	// add a group for partial transcription
	obs_properties_t *partial_group = obs_properties_create();
	obs_properties_add_group(ppts, "partial_group", MT_("partial_transcription"),
				 OBS_GROUP_CHECKABLE, partial_group);

	// add text info
	obs_properties_add_text(partial_group, "partial_info", MT_("partial_transcription_info"),
				OBS_TEXT_INFO);

	// add slider for partial latecy
	obs_properties_add_int_slider(partial_group, "partial_latency", MT_("partial_latency"), 500,
				      3000, 50);
}

void add_whisper_backend_group_properties(obs_properties_t *ppts,
					  struct transcription_filter_data *gf)
{
	// add a group for setting the whisper backend(s) to use
	obs_properties_t *backend_group = obs_properties_create();
	obs_properties_add_group(ppts, "backend_group", MT_("backend_group"), OBS_GROUP_NORMAL,
				 backend_group);

	obs_property_t *backend_device =
		obs_properties_add_list(backend_group, "backend_device", MT_("backend_device"),
					OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);

	obs_property_list_add_int(backend_device, "CPU only", -1);
	for (size_t i = 0; i < gf->gpu_devices.size(); i++) {
		auto name = gf->gpu_devices.at(i).device_name;
		auto description = gf->gpu_devices.at(i).device_description;
		obs_property_list_add_int(
			backend_device,
			std::string("GPU: ").append(name).append(" - ").append(description).c_str(),
			i);
	}

	obs_property_t *enable_flash_attn = obs_properties_add_bool(
		backend_group, "enable_flash_attn", MT_("enable_flash_attn"));
	obs_property_set_long_description(enable_flash_attn, MT_("enable_flash_attn_tooltip"));
}

void add_sermon_caption_properties(obs_properties_t *ppts, transcription_filter_data *gf)
{
	auto group = obs_properties_create();
	obs_properties_add_group(ppts, "sermon_caption_group",
				 "Korean sermon / readable English captions", OBS_GROUP_NORMAL,
				 group);
	auto preset = obs_properties_add_list(group, "sermon_preset", "Korean sermon preset",
					      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(preset, "Custom settings", 0);
	obs_property_list_add_int(preset, "Apply RTX 4070 + Google recommendations", 1);
	obs_property_list_add_int(preset, "Apply November adaptive captions (keep provider and model)", 2);
	obs_property_set_modified_callback2(
		preset,
		[](void *data, obs_properties_t *, obs_property_t *, obs_data_t *settings) {
			const auto choice = obs_data_get_int(settings, "sermon_preset");
			if (choice == 2) {
				// Presentation-only preset: no changes to ASR, credentials, provider or routing.
				obs_data_set_bool(settings, "sermon_mode", true);
				obs_data_set_bool(settings, "english_adaptive_grouping", true);
				obs_data_set_int(settings, "english_line_chars", 46);
				obs_data_set_int(settings, "english_reading_cps", 17);
				obs_data_set_int(settings, "english_min_dwell", 1500);
				obs_data_set_int(settings, "english_max_dwell", 6000);
				obs_data_set_int(settings, "english_max_age", 10000);
				obs_data_set_int(settings, "sermon_preset", 0);
				return true;
			}
			if (choice != 1)
				return false;
			auto filter = static_cast<transcription_filter_data *>(data);
			obs_data_set_bool(settings, "sermon_mode", true);
			obs_data_set_string(settings, "whisper_language_select", "ko");
			obs_data_set_bool(settings, "whisper_translate", false);
			obs_data_set_bool(settings, "translate", false);
			obs_data_set_bool(settings, "translate_cloud", true);
			obs_data_set_string(settings, "translate_cloud_provider", "google");
			obs_data_set_string(settings, "translate_cloud_target_language", "en");
			obs_data_set_bool(settings, "translate_cloud_only_full_sentences", true);
			obs_data_set_bool(settings, "buffered_output", false);
			obs_data_set_int(settings, "vad_mode", VAD_MODE_HYBRID);
			obs_data_set_int(settings, "segment_duration", 5000);
			obs_data_set_bool(settings, "partial_group", true);
			obs_data_set_int(settings, "partial_latency", 1500);
			obs_data_set_int(settings, "english_line_chars", 42);
			obs_data_set_int(settings, "english_reading_cps", 16);
			obs_data_set_int(settings, "english_min_dwell", 3000);
			obs_data_set_int(settings, "english_max_dwell", 6000);
			obs_data_set_int(settings, "english_max_age", 10000);
			for (size_t i = 0; i < filter->gpu_devices.size(); ++i) {
				const std::string name = filter->gpu_devices[i].device_name;
				if (name.find("CUDA") != std::string::npos) {
					obs_data_set_int(settings, "backend_device",
							 static_cast<long long>(i));
					break;
				}
			}
			obs_data_set_int(settings, "sermon_preset", 0);
			return true;
		},
		gf);
	obs_properties_add_text(
		group, "translation_hotkey_info",
		"LocalVocal hotkeys: F7 pauses Google/OpenAI cloud requests and hides caption outputs; "
		"F8 resumes without muting the microphone or unloading Whisper. "
		"Check Settings > Hotkeys and remove duplicate old F7/F8 scene-item bindings.",
		OBS_TEXT_INFO);
	obs_properties_add_bool(group, "sermon_mode",
				"Readable cloud captions + bounded continuous speech");
	obs_properties_add_bool(group, "cloud_audit_enabled",
				"Save local translation audit (contains spoken text; opt-in)");
	obs_properties_add_int_slider(group, "cloud_audit_retention_days",
				      "Audit retention (days; first enabled filter per OBS session)", 1, 90, 1);
	obs_properties_add_text(group, "cloud_audit_info",
		"Local JSONL in the plugin_config/obs-localvocal/translation-audit folder. "
		"Includes source and translated speech; no API credentials or prompt cards. "
		"Off by default. Retention is applied at the next audit session start. "
		"Only enable with permission to retain the spoken content.", OBS_TEXT_INFO);
	obs_properties_add_bool(group, "english_adaptive_grouping",
				"Adaptive grouping (ready final captions only; no added wait)");
	obs_properties_add_int_slider(group, "english_line_chars",
				      "English characters per line (two lines)", 24, 60, 1);
	obs_properties_add_int_slider(group, "english_reading_cps",
				      "Reading speed (characters/second)", 10, 25, 1);
	obs_properties_add_int_slider(group, "english_min_dwell",
				      "Minimum English display time (ms)", 1000, 6000, 100);
	obs_properties_add_int_slider(group, "english_max_dwell",
				      "Maximum English display time (ms)", 3000, 10000, 100);
	obs_properties_add_int_slider(group, "english_max_age", "Maximum waiting age (ms)", 6000,
				      30000, 1000);
	obs_properties_add_text(
		group, "sermon_info",
		"Keeps your model and API key. Confirm Turbo V3 Q5, CUDA load logs and English output routing. "
		"The preset is a test starting point, not a measured optimum. Full translations are not paraphrased. "
		"Overload/expired captions are reported in the OBS log; a separate Korean/English transcript is recommended.",
		OBS_TEXT_INFO);
}

#if defined(LOCALVOCAL_NEMO_ASR) || defined(ENABLE_TRANSCRIBE_CPP)
static bool asr_backend_visibility(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const std::string selected = obs_data_get_string(settings, "asr_backend");
	const bool whisper = selected.empty() || selected == "whisper";
	const bool nemo = selected == "nemo";
	const bool transcribe = selected == "transcribe_cpp";
	const bool advanced = obs_data_get_int(settings, "advanced_settings_mode") == 1;
	const auto visible = [props](const char *name, bool show) {
		if (auto *property = obs_properties_get(props, name))
			obs_property_set_visible(property, show);
	};
	visible("nemo_options", nemo);
	visible("transcribe_options", transcribe);
	visible("transcription_group", whisper);
	visible("backend_group", whisper);
	visible("whisper_params_group", whisper && advanced);
	visible("partial_group", whisper && advanced);
	visible("whisper_language_select", !transcribe);
#ifdef ENABLE_TRANSCRIBE_CPP
	visible("transcribe_device_ordinal", transcribe && std::string(obs_data_get_string(settings, "transcribe_device")) == "vulkan");
#endif
#ifdef LOCALVOCAL_MANAGED_ASR
	const bool managed = obs_data_get_bool(settings, "asr_managed");
	visible("asr_managed", nemo);
	visible("asr_managed_device", nemo && managed);
	visible("asr_managed_info", nemo && managed);
	visible("manage_asr_engines", nemo);
	visible("nemo_managed_gpu", nemo && managed && advanced);
	visible("nemo_right_context", nemo && managed && advanced);
	visible("nemo_port", nemo && !managed);
#endif
	for (const auto *key : {"vad_mode", "vad_threshold", "duration_filter_threshold", "segment_duration"})
		visible(key, !nemo);
	return true;
}

static void add_asr_backend_properties(obs_properties_t *props)
{
	auto *selector = obs_properties_add_list(props, "asr_backend", "Speech recognition backend",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(selector, "Whisper.cpp (default)", "whisper");
#ifdef LOCALVOCAL_MANAGED_ASR
	obs_properties_add_button2(props, "manage_asr_engines", "Manage NeMo engine (install / verify / remove)",
		[](obs_properties_t *, obs_property_t *, void *) {
			localvocal::asr::open_managed_asr_manager((QWidget *)obs_frontend_get_main_window());
			return false;
		}, nullptr);
	auto *mode = obs_properties_add_bool(props, "asr_managed", "Automatically run installed NeMo service");
	obs_property_set_modified_callback(mode, asr_backend_visibility);
	auto *device = obs_properties_add_list(props, "asr_managed_device", "Local ASR device",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(device, "NVIDIA CUDA", "cuda");
	obs_property_list_add_string(device, "Vulkan", "vulkan");
	obs_property_list_add_string(device, "CPU", "cpu");
	obs_properties_add_text(props, "asr_managed_info",
		"Install the matching device in Manage NeMo engine. Enable or re-enable the filter to start it. No automatic downloads.",
		OBS_TEXT_INFO);
#endif
#ifdef ENABLE_TRANSCRIBE_CPP
	obs_property_list_add_string(selector, "transcribe.cpp (experimental native worker)", "transcribe_cpp");
	{
	auto *group = obs_properties_create();
	obs_properties_add_group(props, "transcribe_options", "transcribe.cpp experimental", OBS_GROUP_NORMAL, group);
	auto *models = obs_properties_add_list(group, "transcribe_model", "Installed speech model",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	for (const auto &model : get_sorted_models_info(MODEL_TYPE_TRANSCRIPTION_GGUF))
		if (localvocal::model_installed_locally(model))
			obs_property_list_add_string(models, model.friendly_name.c_str(), model.friendly_name.c_str());
	obs_properties_add_button2(group, "manage_transcribe_models", "Manage Models (search / download)",
		[](obs_properties_t *props, obs_property_t *, void *) {
			open_localvocal_model_library((QWidget *)obs_frontend_get_main_window(), MODEL_TYPE_TRANSCRIPTION_GGUF);
			if (auto *selector = obs_properties_get(props, "transcribe_model")) {
				obs_property_list_clear(selector);
				for (const auto &model : get_sorted_models_info(MODEL_TYPE_TRANSCRIPTION_GGUF))
					if (localvocal::model_installed_locally(model))
						obs_property_list_add_string(selector, model.friendly_name.c_str(), model.friendly_name.c_str());
			}
			return true;
		}, nullptr);
	auto *native_device = obs_properties_add_list(group, "transcribe_device", "Recognition device",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(native_device, "CPU", "cpu");
	obs_property_list_add_string(native_device, "Vulkan GPU", "vulkan");
	obs_properties_add_int(group, "transcribe_device_ordinal", "Vulkan GPU ordinal", 0, 15, 1);
	obs_property_set_modified_callback(native_device, [](obs_properties_t *props, obs_property_t *, obs_data_t *s) {
		if (auto *prop = obs_properties_get(props, "transcribe_device_ordinal"))
			obs_property_set_visible(prop, std::string(obs_data_get_string(s, "transcribe_device")) == "vulkan");
		return true;
	});
	auto *lang = obs_properties_add_list(group, "transcribe_language",
		"transcribe.cpp source language", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(lang, "Korean", "ko");
	obs_property_list_add_string(lang, "English", "en");
	obs_properties_add_int(group, "transcribe_timeout_ms", "Inference timeout (ms)", 1000, 10000, 500);
	obs_properties_add_text(group, "transcribe_backend_info",
		"Native worker starts automatically. Install an approved GGUF in Manage Models. Finalized VAD segments only; Whisper decoding settings do not apply.",
		OBS_TEXT_INFO);

	obs_property_set_visible(obs_properties_get(props, "transcribe_options"), false);
	}
#endif
#ifdef LOCALVOCAL_NEMO_ASR
	obs_property_list_add_string(selector, "NeMo-Speech.cpp (experimental local service)", "nemo");
	{
	auto *group = obs_properties_create();
	obs_properties_add_group(props, "nemo_options", "NeMo-Speech.cpp experimental", OBS_GROUP_NORMAL, group);
#ifdef LOCALVOCAL_MANAGED_ASR
	obs_properties_add_int(group, "nemo_managed_gpu", "Managed GPU index", 0, 15, 1);
	auto *right = obs_properties_add_list(group, "nemo_right_context", "Encoder right-context frames",
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	for (int frames : {0, 1, 3, 6, 13})
		obs_property_list_add_int(right, std::to_string(frames).c_str(), frames);
#endif
	obs_properties_add_text(group, "nemo_model_info",
		"Nemotron 3.5 ASR Streaming 0.6B Q8. "
		"Choose Korean or English in General > Language. See docs/experimental-nemo-asr.md.", OBS_TEXT_INFO);
	obs_properties_add_int(group, "nemo_port", "Loopback service port", 1024, 65535, 1);
	auto *chunk = obs_properties_add_list(group, "nemo_chunk_ms", "PCM transport chunk (ms)", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	for (int ms : {80, 160, 320, 560})
		obs_property_list_add_int(chunk, std::to_string(ms).c_str(), ms);
	obs_properties_add_int_slider(group, "nemo_endpoint_ms", "Endpoint silence (ms)", 200, 2000, 50);
	obs_properties_add_bool(group, "nemo_punctuation", "Automatic punctuation");
	obs_property_set_visible(obs_properties_get(props, "nemo_options"), false);
	}
#endif
	obs_property_set_modified_callback(selector, asr_backend_visibility);
}
#endif

obs_properties_t *transcription_filter_properties(void *data)
{
	struct transcription_filter_data *gf =
		static_cast<struct transcription_filter_data *>(data);

	obs_properties_t *ppts = obs_properties_create();

	// add a drop down selection for advanced vs simple settings
	obs_property_t *advanced_settings = obs_properties_add_list(ppts, "advanced_settings_mode",
								    MT_("advanced_settings_mode"),
								    OBS_COMBO_TYPE_LIST,
								    OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(advanced_settings, MT_("simple_mode"), 0);
	obs_property_list_add_int(advanced_settings, MT_("advanced_mode"), 1);
	obs_property_set_modified_callback(advanced_settings, advanced_settings_callback);

#if defined(LOCALVOCAL_NEMO_ASR) || defined(ENABLE_TRANSCRIBE_CPP)
	add_asr_backend_properties(ppts);
#endif
	add_general_group_properties(ppts);
	add_sermon_caption_properties(ppts, gf);
	add_whisper_backend_group_properties(ppts, gf);
	add_transcription_group_properties(ppts, gf);
	add_translation_group_properties(ppts);
	add_translation_cloud_group_properties(ppts);
#ifdef ENABLE_WEBVTT
	add_webvtt_group_properties(ppts);
#endif
	add_file_output_group_properties(ppts);
	add_buffered_output_group_properties(ppts);
	add_advanced_group_properties(ppts, gf);
	add_logging_group_properties(ppts);
	add_partial_group_properties(ppts);
	add_whisper_params_group_properties(ppts);
#if defined(LOCALVOCAL_NEMO_ASR) || defined(ENABLE_TRANSCRIBE_CPP)
	if (gf && gf->context) {
		obs_data_t *settings = obs_source_get_settings(gf->context);
		if (settings) {
			asr_backend_visibility(ppts, nullptr, settings);
			obs_data_release(settings);
		}
	}
#endif

	// Add a informative text about the plugin
	obs_properties_add_text(
		ppts, "info",
		QString(PLUGIN_INFO_TEMPLATE).arg(PLUGIN_VERSION).toStdString().c_str(),
		OBS_TEXT_INFO);

	UNUSED_PARAMETER(data);
	return ppts;
}

void transcription_filter_defaults(obs_data_t *s)
{
	obs_log(LOG_DEBUG, "filter defaults");

	obs_data_set_default_bool(s, "buffered_output", false);
	obs_data_set_default_int(s, "buffer_num_lines", 2);
	obs_data_set_default_int(s, "buffer_num_chars_per_line", 30);
	obs_data_set_default_int(s, "buffer_output_type",
				 (int)TokenBufferSegmentation::SEGMENTATION_TOKEN);

	obs_data_set_default_bool(s, "vad_mode", VAD_MODE_ACTIVE);
	obs_data_set_default_double(s, "vad_threshold", 0.65);
	obs_data_set_default_double(s, "duration_filter_threshold", 2.25);
	obs_data_set_default_int(s, "segment_duration", 7000);
	obs_data_set_default_int(s, "log_level", LOG_DEBUG);
	obs_data_set_default_bool(s, "log_words", false);
	obs_data_set_default_bool(s, "caption_to_stream", false);
	obs_data_set_default_string(s, "whisper_model_path", "Whisper Tiny English (74Mb)");
#if defined(LOCALVOCAL_NEMO_ASR) || defined(ENABLE_TRANSCRIBE_CPP)
	obs_data_set_default_string(s, "asr_backend", "whisper");
#ifdef LOCALVOCAL_MANAGED_ASR
	obs_data_set_default_bool(s, "asr_managed", true);
	obs_data_set_default_string(s, "asr_managed_device", "cuda");
	obs_data_set_default_int(s, "nemo_managed_gpu", 0);
	obs_data_set_default_int(s, "nemo_right_context", 1);
#endif
#endif
#ifdef LOCALVOCAL_NEMO_ASR
	obs_data_set_default_int(s, "nemo_port", 8080);
	obs_data_set_default_int(s, "nemo_chunk_ms", 160);
	obs_data_set_default_int(s, "nemo_endpoint_ms", 800);
	obs_data_set_default_bool(s, "nemo_punctuation", true);
#endif
#ifdef ENABLE_TRANSCRIBE_CPP
	obs_data_set_default_string(s, "transcribe_language", "ko");
	obs_data_set_default_string(s, "transcribe_model", "Nemotron 3.5 ASR 0.6B Q8 (751 MB)");
	obs_data_set_default_string(s, "transcribe_device", "vulkan");
	obs_data_set_default_int(s, "transcribe_device_ordinal", 0);
	obs_data_set_default_int(s, "transcribe_timeout_ms", 5000);
#endif
	obs_data_set_default_string(s, "whisper_language_select", "en");
	obs_data_set_default_string(s, "subtitle_sources", "none");
	obs_data_set_default_bool(s, "process_while_muted", false);
	obs_data_set_default_bool(s, "subtitle_save_srt", false);
	obs_data_set_default_bool(s, "truncate_output_file", false);
	obs_data_set_default_bool(s, "only_while_recording", false);
	obs_data_set_default_bool(s, "rename_file_to_match_recording", true);
	obs_data_set_default_int(s, "min_sub_duration", 1000);
	obs_data_set_default_int(s, "max_sub_duration", 3000);
	obs_data_set_default_bool(s, "advanced_settings", false);
	obs_data_set_default_double(s, "sentence_psum_accept_thresh", 0.4);
	obs_data_set_default_bool(s, "partial_group", true);
	obs_data_set_default_int(s, "partial_latency", 1100);

	// translation options
	obs_data_set_default_bool(s, "translate", false);
	obs_data_set_default_string(s, "translate_target_language", "__es__");
	obs_data_set_default_int(s, "translate_add_context", 1);
	obs_data_set_default_bool(s, "translate_only_full_sentences", true);
	obs_data_set_default_string(s, "translate_model", "whisper-based-translation");
	obs_data_set_default_string(s, "translation_model_path_external", "");
	obs_data_set_default_int(s, "translation_device", -1);
	obs_data_set_default_int(s, "translation_cuda_index", 0);
	obs_data_set_default_int(s, "translation_cpu_threads", 0);
	obs_data_set_default_int(s, "translate_input_tokenization_style", INPUT_TOKENIZAION_M2M100);
	obs_data_set_default_double(s, "translation_sampling_temperature", 0.1);
	obs_data_set_default_double(s, "translation_repetition_penalty", 2.0);
	obs_data_set_default_int(s, "translation_beam_size", 1);
	obs_data_set_default_int(s, "translation_max_decoding_length", 65);
	obs_data_set_default_int(s, "translation_no_repeat_ngram_size", 1);
	obs_data_set_default_int(s, "translation_max_input_length", 65);

	// Opt-in sermon preset. Existing installations retain their chosen recognition settings.
	obs_data_set_default_int(s, "sermon_preset", 0);
	obs_data_set_default_bool(s, "sermon_mode", false);
	obs_data_set_default_bool(s, "english_adaptive_grouping", true);
	obs_data_set_default_bool(s, "cloud_audit_enabled", false);
	obs_data_set_default_int(s, "cloud_audit_retention_days", 30);
	obs_data_set_default_int(s, "english_line_chars", 46);
	obs_data_set_default_int(s, "english_reading_cps", 17);
	obs_data_set_default_int(s, "english_min_dwell", 1500);
	obs_data_set_default_int(s, "english_max_dwell", 6000);
	obs_data_set_default_int(s, "english_max_age", 10000);

	// cloud translation options
	obs_data_set_default_bool(s, "translate_cloud", false);
	obs_data_set_default_string(s, "translate_cloud_provider", "google");
	obs_data_set_default_bool(s, "translate_cloud_credentials_migrated", false);
	obs_data_set_default_string(s, "translate_cloud_google_api_key", "");
	obs_data_set_default_string(s, "translate_cloud_openai_api_key", "");
	obs_data_set_default_string(s, "translate_cloud_chat_profile", "gemini");
	obs_data_set_default_int(s, "translate_cloud_chat_context", 3);
	obs_data_set_default_string(s, "translate_cloud_chat_sermon_card", "");
	obs_data_set_default_string(s, "translate_cloud_openai_model", "gpt-6-luna");
	obs_data_set_default_int(s, "translate_cloud_openai_context", 0);
	obs_data_set_default_string(s, "translate_cloud_openai_sermon_context_card", "");
	obs_data_set_default_bool(s, "translate_cloud_openai_store_response", false);
	obs_data_set_default_string(s, "translate_cloud_openai_reasoning_effort", "none");
	obs_data_set_default_double(s, "translate_cloud_openai_budget_usd", 0.0);
	obs_data_set_default_string(s, "translate_cloud_target_language", "en");
	obs_data_set_default_string(s, "translate_cloud_output", "none");
	obs_data_set_default_bool(s, "translate_cloud_only_full_sentences", true);
	obs_data_set_default_string(s, "translate_cloud_api_key", "");
	obs_data_set_default_string(s, "translate_cloud_secret_key", "");
	obs_data_set_default_bool(s, "translate_cloud_deepl_free", true);
	obs_data_set_default_string(s, "translate_cloud_region", "eastus");
	obs_data_set_default_string(s, "translate_cloud_endpoint",
				    "http://localhost:5000/translate");
	obs_data_set_default_string(
		s, "translate_cloud_body",
		"{\n\t\"text\":\"{{sentence}}\",\n\t\"source\":\"{{source_language}}\",\n\t\"target\":\"{{target_language}}\"\n}");
	obs_data_set_default_string(s, "translate_cloud_response_json_path", "translations.0.text");

	// webvtt options
	obs_data_set_default_int(s, "webvtt_latency_to_video_in_msecs", 10'000);
	obs_data_set_default_int(s, "webvtt_send_frequency_hz", 2);

	// backend options
	obs_data_set_default_int(s, "backend_device", -1);
	obs_data_set_default_bool(s, "enable_flash_attn", false);

	// Whisper parameters
	apply_whisper_params_defaults_on_settings(s);
}
