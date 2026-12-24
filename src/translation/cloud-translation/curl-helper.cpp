#include "curl-helper.h"
#include <algorithm>
#include <mutex>
#include <memory>

bool CurlHelper::is_initialized_ = false;
std::mutex CurlHelper::curl_mutex_;

CurlHelper::CurlHelper()
{
	std::lock_guard<std::mutex> lock(curl_mutex_);
	if (!is_initialized_) {
		if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
			throw TranslationError("Failed to initialize CURL");
		}
		is_initialized_ = true;
	}
}

CurlHelper::~CurlHelper()
{
	// Don't call curl_global_cleanup() in destructor
	// Let it clean up when the program exits
}

size_t CurlHelper::WriteCallback(void *contents, size_t size, size_t nmemb, void *userp)
{
	if (!userp) {
		return 0;
	}

	size_t realsize = size * nmemb;
	auto *str = static_cast<std::string *>(userp);
	try {
		str->append(static_cast<char *>(contents), realsize);
		return realsize;
	} catch (const std::exception &) {
		return 0; // Return 0 to indicate error to libcurl
	}
}

std::string CurlHelper::urlEncode(CURL *curl, const std::string &value)
{
	if (!curl) {
		throw TranslationError("Invalid CURL handle for URL encoding");
	}

	std::unique_ptr<char, decltype(&curl_free)> escaped(
		curl_easy_escape(curl, value.c_str(), (int)value.length()), curl_free);

	if (!escaped) {
		throw TranslationError("Failed to URL encode string");
	}

	return std::string(escaped.get());
}

struct curl_slist *CurlHelper::createBasicHeaders(const std::string &content_type)
{
	struct curl_slist *headers = nullptr;

	try {
		headers = curl_slist_append(headers, ("Content-Type: " + content_type).c_str());

		if (!headers) {
			throw TranslationError("Failed to create HTTP headers");
		}

		return headers;
	} catch (...) {
		if (headers) {
			curl_slist_free_all(headers);
		}
		throw;
	}
}

void CurlHelper::setSSLVerification(CURL *curl, bool verify)
{
	if (!curl) {
		throw TranslationError("Invalid CURL handle for SSL configuration");
	}

	long verify_peer = verify ? 1L : 0L;
	long verify_host = verify ? 2L : 0L;

	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, verify_peer);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, verify_host);
}

namespace {
int cancel_transfer(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
	const auto *cancelled = static_cast<const std::atomic<bool> *>(user);
	return cancelled && cancelled->load() ? 1 : 0;
}
} // namespace

CURLcode CurlHelper::performControlled(CURL *curl, std::atomic<bool> *cancelled,
				      long timeout_ms)
{
	if (!curl)
		return CURLE_BAD_FUNCTION_ARGUMENT;
	if (cancelled && cancelled->load())
		return CURLE_ABORTED_BY_CALLBACK;
	if (timeout_ms <= 0)
		return CURLE_OPERATION_TIMEDOUT;
	const long timeout = (std::min)(5000L, timeout_ms);
	CURLcode status;
	if ((status = curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L)) != CURLE_OK ||
	    (status = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
				       (std::min)(2000L, timeout))) != CURLE_OK ||
	    (status = curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout)) != CURLE_OK ||
	    (status = curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L)) != CURLE_OK ||
	    (status = curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_transfer)) != CURLE_OK ||
	    (status = curl_easy_setopt(curl, CURLOPT_XFERINFODATA,
				       cancelled)) != CURLE_OK)
		return status;
	status = curl_easy_perform(curl);
	return cancelled && cancelled->load() ? CURLE_ABORTED_BY_CALLBACK : status;
}
