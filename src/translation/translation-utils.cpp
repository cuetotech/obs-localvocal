#include <obs-module.h>
#include "translation-includes.h"
#include "translation.h"
#include "translation-utils.h"
#include "plugin-support.h"
#include "model-utils/model-downloader.h"
#include "model-utils/installed-models.h"
#include <filesystem>

void start_translation(struct transcription_filter_data *gf,
		       const ctranslate2::TranslationOptions &options)
{
	gf->model_callbacks->cancel(1);
	gf->translate = false;
	gf->native_config.model_path.clear();
	gf->native_config.options = options;
	try {
		std::string model_path;
		if (gf->translation_model_index == "!!!external!!!") {
			model_path = gf->translation_model_path_external;
			if (model_path.empty() || !std::filesystem::is_directory(std::filesystem::u8path(model_path))) {
				obs_log(LOG_ERROR, "CT2 external model folder is not accessible");
				return;
			}
		} else {
			const auto found = models_info().find(gf->translation_model_index);
			if (found == models_info().end() || !localvocal::model_installed_locally(found->second)) {
				obs_log(LOG_ERROR, "Local translation model is not installed. Open Manage Models.");
				return;
			}
			const auto folder = find_model_folder(found->second);
			if (!folder)
				return;
			model_path = folder->string();
		}
		if (!gf->native_engine)
			gf->native_engine = std::make_shared<localvocal::NativeTranslationEngine>();
		if (!gf->native_pipeline)
			gf->native_pipeline = std::make_unique<localvocal::TranslationCaptionPipeline<CloudCaptionContext>>();
		gf->native_config.model_path = std::move(model_path);
		gf->translate = true;
		obs_log(LOG_INFO, "CT2 model configured for asynchronous initialization");
	} catch (const std::exception &e) {
		obs_log(LOG_ERROR, "Cannot configure CT2 model: %s", e.what());
	}
}
