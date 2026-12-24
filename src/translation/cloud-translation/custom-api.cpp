#include "custom-api.h"
#include "custom-api-json.h"
#include "curl-helper.h"
#include <stdexcept>

CustomApiTranslator::CustomApiTranslator(const std::string &endpoint,
					 const std::string &body_template,
					 const std::string &response_json_path,
					 std::shared_ptr<std::atomic<bool>> cancelled, long timeout_ms)
	: endpoint_(endpoint),
	  body_template_(body_template),
	  response_json_path_(response_json_path),
	  curl_helper_(std::make_unique<CurlHelper>()),
	  cancelled_(cancelled),
	  timeout_ms_(timeout_ms)
{
}

CustomApiTranslator::~CustomApiTranslator() = default;

std::string CustomApiTranslator::translate(const std::string &text, const std::string &target_lang,
					   const std::string &source_lang)
{
	std::string body = render_custom_api_body(body_template_, text, target_lang, source_lang);
	std::string response;

	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
								 curl_easy_cleanup);

	if (!curl) {
		throw std::runtime_error("Failed to initialize CURL session");
	}

	// Set up curl options
	curl_easy_setopt(curl.get(), CURLOPT_URL, endpoint_.c_str());
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, CurlHelper::WriteCallback);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);

	// Set up POST request
	curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());

	// Set up headers
	struct curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Content-Type: application/json");
	curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers);

	// Perform request
	CURLcode res = CurlHelper::performControlled(curl.get(), cancelled_.get(), timeout_ms_);

	// Clean up headers
	curl_slist_free_all(headers);

	if (res != CURLE_OK) {
		throw TranslationError(std::string("CURL request failed: ") +
				       curl_easy_strerror(res));
	}

	return parseResponse(response);
}

std::string CustomApiTranslator::parseResponse(const std::string &response_str)
{
	return parse_custom_api_response(response_str, response_json_path_);
}
