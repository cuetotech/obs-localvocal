#pragma once
#include "ITranslator.h"
#include <atomic>
#include <memory>
#include <string>

class CurlHelper; // Forward declaration

class CustomApiTranslator : public ITranslator {
public:
	explicit CustomApiTranslator(const std::string &endpoint, const std::string &body_template,
				     const std::string &response_json_path,
				     std::shared_ptr<std::atomic<bool>> cancelled = {},
				     long timeout_ms = 5000);
	~CustomApiTranslator() override;

	std::string translate(const std::string &text, const std::string &target_lang,
			      const std::string &source_lang = "auto") override;

private:
	std::string parseResponse(const std::string &response_str);

	std::string endpoint_;
	std::string body_template_;
	std::string response_json_path_;
	std::unique_ptr<CurlHelper> curl_helper_;
	std::shared_ptr<std::atomic<bool>> cancelled_;
	long timeout_ms_;
};
