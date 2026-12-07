#include "transcribe-client.h"
#include "transcription-filter-data.h"
#include "plugin-support.h"
#include <obs-module.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <limits>

namespace localvocal::asr {
namespace {
struct CancelState {
	transcription_filter_data *gf;
	uint64_t generation;
};
bool cancelled(const CancelState &s)
{
	return !s.gf->transcribe_running.load() || !s.gf->active.load() ||
	       s.gf->transcribe_muted.load() || s.gf->clear_buffers.load() ||
	       s.gf->caption_generation.load() != s.generation;
}
int progress(void *opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
	return cancelled(*static_cast<const CancelState *>(opaque)) ? 1 : 0;
}
size_t bounded_write(char *data, size_t size, size_t count, void *opaque)
{
	auto &out = *static_cast<std::string *>(opaque);
	if (size && count > (std::numeric_limits<size_t>::max)() / size)
		return 0;
	const size_t length = size * count;
	if (length > transcribe_max_reply_bytes || out.size() > transcribe_max_reply_bytes - length)
		return 0;
	out.append(data, length);
	return length;
}
bool header(std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> &headers,
	    const std::string &value)
{
	auto *next = curl_slist_append(headers.get(), value.c_str());
	if (!next)
		return false;
	headers.release();
	headers.reset(next);
	return true;
}
}
TranscribeConfig read_transcribe_settings(obs_data *s)
{
	TranscribeConfig config;
	config.language = obs_data_get_string(s, "transcribe_language");
	config.model = obs_data_get_string(s, "transcribe_model_id");
	config.port = static_cast<int>(obs_data_get_int(s, "transcribe_port"));
	config.timeout_ms = static_cast<int>(obs_data_get_int(s, "transcribe_timeout_ms"));
#ifdef LOCALVOCAL_MANAGED_ASR
	config.managed = obs_data_get_bool(s, "asr_managed");
	if (config.managed) {
		config.model = obs_data_get_string(s, "transcribe_managed_model");
		config.port = 0;
		return config; // The worker obtains its private port/token from the supervisor.
	}
#endif
	try {
		std::ifstream in(std::filesystem::u8path(obs_data_get_string(s, "transcribe_token_file")),
				std::ios::binary);
		char bytes[67]{};
		in.read(bytes, sizeof(bytes));
		config.token.assign(bytes, static_cast<size_t>(in.gcount()));
		while (!config.token.empty() && (config.token.back() == '\r' || config.token.back() == '\n'))
			config.token.pop_back();
	} catch (...) {
		config.token.clear();
	}
	return config;
}
std::optional<std::string> request_transcription(transcription_filter_data *gf,
	const float *pcm, size_t frames, uint64_t generation)
{
	const CancelState cancel{gf, generation};
	if (cancelled(cancel))
		return {};
	const auto &config = gf->transcribe_config; // Immutable for this worker's lifetime.
	const auto now = std::chrono::steady_clock::now();
	if (now < gf->transcribe_retry_after)
		return {};
	auto fail = [&]() -> std::optional<std::string> {
		if (!cancelled(cancel)) {
			gf->transcribe_retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(1);
			obs_log(LOG_WARNING, "transcribe.cpp ASR request failed or service unavailable; no fallback, audio unchanged");
		}
		return {};
	};
	try {
		const auto body = pcm16le(pcm, frames);
		if (body.empty() || !config.valid())
			return fail();
		const auto id = std::to_string(++gf->transcribe_request_id);
		std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
		std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
		if (!curl || !header(headers, "Content-Type: application/octet-stream") ||
		    !header(headers, "Expect:") ||
		    !header(headers, "X-Somang-Token: " + config.token) ||
		    !header(headers, "X-Somang-Model: " + config.model) ||
		    !header(headers, "X-Somang-Language: " + config.language) ||
		    !header(headers, "X-Somang-Request: " + id))
			return fail();
		const std::string url = "http://127.0.0.1:" + std::to_string(config.port) + "/v1/somang/transcribe";
		std::string response;
		curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
		curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "*");
		curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 500L);
		curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(config.timeout_ms));
		curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
		curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.data());
		curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
		curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
		curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, bounded_write);
		curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
		curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, progress);
		curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &cancel);
		if (curl_easy_perform(curl.get()) != CURLE_OK || cancelled(cancel))
			return fail();
		long status = 0;
		curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
		if (status != 200)
			return fail();
		const auto result = nlohmann::json::parse(response, nullptr, false);
		if (!result.is_object() || result.value("protocol", 0) != 1 ||
		    result.value("request_id", std::string{}) != id ||
		    result.value("model", std::string{}) != config.model ||
		    result.value("language", std::string{}) != config.language ||
		    !valid_transcribe_commit(result.value("runtime_commit", std::string{}), config.managed) ||
		    result.value("frames", size_t{0}) != frames ||
		    !result.contains("text") || !result["text"].is_string())
			return fail();
		auto text = result["text"].get<std::string>();
		if (text.size() > transcribe_max_text_bytes || text.find('\0') != std::string::npos || cancelled(cancel))
			return fail();
		return text;
	} catch (...) {
		return fail(); // Never print request/response, token or exception body.
	}
}
} // namespace localvocal::asr
