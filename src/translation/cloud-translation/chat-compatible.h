#pragma once
#include "ITranslator.h"
#include "translation-cloud.h"
#include <utility>

class ChatCompatibleTranslator final : public ITranslator {
public:
	explicit ChatCompatibleTranslator(CloudTranslatorConfig config) : config_(std::move(config)) {}
	std::string translate(const std::string &text, const std::string &target_lang,
			      const std::string &source_lang = "auto") override;
private:
	CloudTranslatorConfig config_;
};
