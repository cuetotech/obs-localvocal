#pragma once

#include <string>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>
#include "captions/caption-audit-types.h"

struct OpenAIUsageTracker {
	std::atomic<uint64_t> requests{0};
	std::atomic<uint64_t> input_tokens{0};
	std::atomic<uint64_t> cached_tokens{0};
	std::atomic<uint64_t> output_tokens{0};
	std::atomic<uint64_t> estimated_nano_usd{0};
};

struct CloudTranslatorConfig {
	std::string provider;
	std::string access_key;         // Main API key/Client ID
	std::string secret_key;         // Secret key/Client secret
	std::string region;             // For AWS / Azure
	std::string model;              // For Claude
	bool free = true;               // For Deepl
	std::string endpoint;           // For Custom API
	std::string body;               // For Custom API
	std::string response_json_path; // For Custom API
	std::shared_ptr<std::atomic<bool>> cancelled;
	long timeout_ms = 5000;
	std::string openai_context; // Previous finalized source-language speech, not the current one.
	std::string openai_sermon_context_card; // Fixed, reference-only card for this service.
	bool openai_store_response = false; // Explicit opt-in to OpenAI server-side response retention.
	std::string openai_reasoning_effort = "none"; // "auto" omits the parameter.
	double openai_session_limit_usd = 0.0; // 0 disables local spending threshold.
	std::shared_ptr<OpenAIUsageTracker> openai_usage;
	std::string chat_reasoning_effort, chat_token_field;
	int chat_token_limit = 0;
	std::string chat_profile_id;
	std::shared_ptr<localvocal::CaptionAuditUsage> audit_usage;
};

inline std::string cloud_cache_key(const CloudTranslatorConfig &config, const std::string &source,
				   const std::string &target, const std::string &text)
{
	std::string key;
	for (const auto &value : std::vector<std::string>{
		     config.provider, config.access_key, config.secret_key, config.region,
		     config.model, config.free ? "free" : "paid", config.endpoint, config.body,
		     config.response_json_path, config.openai_context,
		     config.openai_sermon_context_card, config.openai_reasoning_effort,
		     config.openai_store_response ? "stored-v1" : "private-v1",
		     source, target, text})
		key += std::to_string(value.size()) + ":" + value;
	if (config.provider == "compatible") {
		for (const auto &value : {config.chat_reasoning_effort, config.chat_token_field,
					 std::to_string(config.chat_token_limit)})
			key += std::to_string(value.size()) + ":" + value;
	}
	return key; // In-memory identity only. Never log this value (it includes credentials).
}

std::string translate_cloud(const CloudTranslatorConfig &config, const std::string &text,
			    const std::string &target_lang, const std::string &source_lang);
