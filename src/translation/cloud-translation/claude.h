#pragma once
#include "ITranslator.h"
#include <atomic>
#include <memory>

class CurlHelper; // Forward declaration

class ClaudeTranslator : public ITranslator {
public:
	explicit ClaudeTranslator(const std::string &api_key,
				  const std::string &model = "claude-3-haiku-20240307",
				  std::shared_ptr<std::atomic<bool>> cancelled = {},
				  long timeout_ms = 5000);
	~ClaudeTranslator() override;

	std::string translate(const std::string &text, const std::string &target_lang,
			      const std::string &source_lang = "auto") override;

private:
	std::string parseResponse(const std::string &response_str);
	std::string createSystemPrompt(const std::string &target_lang) const;

	std::string api_key_;
	std::string model_;
	std::unique_ptr<CurlHelper> curl_helper_;
	std::shared_ptr<std::atomic<bool>> cancelled_;
	long timeout_ms_;
};
