#pragma once
#include "translation.h"
#include "translation-includes.h"
#include "plugin-support.h"
#include <atomic>
#include <exception>
#include <memory>

namespace localvocal {
struct NativeTranslationConfig {
	std::string model_path;
	NativeDeviceConfig placement;
	ctranslate2::TranslationOptions options;
	int context_sentences = 0;
	InputTokenizationStyle style = INPUT_TOKENIZAION_M2M100;
};
// Only the destination's worker calls prepare/infer/release. No ASR or OBS filter pointer.
class NativeTranslationEngine {
public:
	void release()
	{
		context_.reset();
		generation_.reset();
		source_.clear();
		target_.clear();
	}
	void prepare(const NativeTranslationConfig &config)
	{
		if (context_ && context_->translator &&
		    context_->local_model_folder_path == config.model_path &&
		    context_->placement == config.placement)
			return;
		release();
		if (config.model_path.empty())
			return;
		try {
			auto ctx = std::make_unique<translation_context>();
			ctx->local_model_folder_path = config.model_path;
			ctx->placement = config.placement;
			if (build_translation_context(*ctx) == OBS_POLYGLOT_TRANSLATION_INIT_SUCCESS)
				context_ = std::move(ctx);
		} catch (const std::exception &e) {
			obs_log(LOG_ERROR, "CT2 worker initialization failed: %s", e.what());
		}
	}
	std::string infer(const NativeTranslationConfig &config, const std::string &text,
			  const std::string &source, const std::string &target, bool final,
			  const std::shared_ptr<std::atomic<bool>> &cancel)
	{
		if (!context_ || !context_->translator || !context_->options || cancel->load() ||
		    context_->local_model_folder_path != config.model_path ||
		    !(context_->placement == config.placement))
			return {};
		if (generation_.lock() != cancel || source_ != source || target_ != target ||
		    context_->input_tokenization_style != config.style ||
		    context_->add_context != config.context_sentences) {
			context_->last_input_tokens.clear();
			context_->last_translation_tokens.clear();
		}
		generation_ = cancel;
		source_ = source;
		target_ = target;
		context_->input_tokenization_style = config.style;
		context_->add_context = config.context_sentences;
		*context_->options = config.options;
		std::string result;
		const auto status = translate(*context_, text, source, target, result, final);
		if (cancel->load()) {
			context_->last_input_tokens.clear();
			context_->last_translation_tokens.clear();
			return {};
		}
		return status == OBS_POLYGLOT_TRANSLATION_SUCCESS ? result : std::string{};
	}
private:
	std::unique_ptr<translation_context> context_;
	std::weak_ptr<std::atomic<bool>> generation_;
	std::string source_, target_;
};
} // namespace localvocal
