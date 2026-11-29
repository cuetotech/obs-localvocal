#pragma once
#include <cctype>
#include "ITranslator.h"
#include "openai-request.h"
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace localvocal {
struct ChatModel {
	std::string id, label, reasoning, token_field;
	int token_limit = 0;
};
struct ChatProfile {
	std::string id, label, endpoint;
	std::vector<ChatModel> models;
};
inline bool chat_loopback(const std::string &url)
{
	static const std::regex pattern(
		R"(^http://(localhost|127\.0\.0\.1)(:[0-9]{1,5})?(/[A-Za-z0-9_.~-]+)*/chat/completions$)");
	return url.size() <= 300 && std::regex_match(url, pattern);
}
inline bool chat_endpoint_valid(const std::string &url)
{
	// No userinfo, query, fragment, escapes, whitespace, or backslashes.
	static const std::regex https(
		R"(^https://[A-Za-z0-9][A-Za-z0-9.-]*(:[0-9]{1,5})?(/[A-Za-z0-9_.~-]+)*/chat/completions$)");
	return url.size() <= 300 && (std::regex_match(url, https) || chat_loopback(url));
}
inline bool chat_key_valid(const std::string &url, const std::string &key)
{
	if (chat_loopback(url))
		return key.empty(); // No bearer secret over plaintext.
	if (key.empty() || key.size() > 4096)
		return false;
	for (unsigned char c : key)
		if (c <= 32 || c >= 127)
			return false;
	return true;
}
inline bool chat_identifier(const std::string &s, size_t limit, bool model)
{
	if (s.empty() || s.size() > limit)
		return false;
	for (unsigned char c : s)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_' || c == '-' ||
		      (model && (c == '.' || c == '/' || c == ':'))))
			return false;
	return true;
}
inline std::string chat_model_setting(const ChatProfile &p)
{
	return "translate_cloud_chat_model_" + p.id;
}
inline std::string chat_key_setting(const ChatProfile &p)
{
	// Exact endpoint identity; editing it requires a fresh credential.
	std::string s = "translate_cloud_chat_key_" + p.id + "_";
	static constexpr char hex[] = "0123456789abcdef";
	for (unsigned char c : p.endpoint) {
		s += hex[c >> 4];
		s += hex[c & 15];
	}
	return s;
}
inline std::string chat_endpoint_setting(const ChatProfile &p)
{
	return "translate_cloud_chat_endpoint_" + p.id;
}
inline std::string initial_chat_catalog_json()
{
	return R"JSON({
  "version": 1,
  "profiles": [
    {
      "id": "gemini",
      "label": "Google Gemini Developer API",
      "endpoint": "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions",
      "models": [
        {"id": "gemini-3.1-flash-lite", "label": "Gemini 3.1 Flash-Lite (economy)", "reasoning_effort": "minimal", "token_field": "max_tokens", "token_limit": 768},
        {"id": "gemini-3.5-flash-lite", "label": "Gemini 3.5 Flash-Lite (comparison)", "token_field": "max_tokens", "token_limit": 768}
      ]
    }
  ]
}
)JSON";
}
inline bool chat_label_valid(const std::string &s)
{
	return !s.empty() && s.size() <= 128 && s.find_first_of("\r\n\t") == std::string::npos &&
	       s.find('\0') == std::string::npos;
}
inline std::vector<ChatProfile> parse_chat_catalog(const nlohmann::json &root)
{
	if (!root.is_object() || root.at("version") != 1 || !root.at("profiles").is_array() ||
	    root.at("profiles").empty() || root.at("profiles").size() > 16)
		throw TranslationError("Invalid compatible model catalog structure");
	std::set<std::string> ids;
	std::vector<ChatProfile> profiles;
	for (const auto &item : root.at("profiles")) {
		ChatProfile p;
		p.id = item.at("id").get<std::string>();
		p.label = item.at("label").get<std::string>();
		p.endpoint = item.at("endpoint").get<std::string>();
		if (!chat_identifier(p.id, 40, false) || !chat_label_valid(p.label) ||
		    !chat_endpoint_valid(p.endpoint) || !ids.insert(p.id).second)
			throw TranslationError("Invalid or duplicate compatible profile");
		const auto &models = item.at("models");
		if (!models.is_array() || models.empty() || models.size() > 64)
			throw TranslationError("Compatible profile needs 1 to 64 models");
		std::set<std::string> model_ids;
		for (const auto &entry : models) {
			ChatModel m;
			m.id = entry.at("id").get<std::string>();
			m.label = entry.at("label").get<std::string>();
			m.reasoning = entry.value("reasoning_effort", std::string{});
			m.token_field = entry.value("token_field", std::string{});
			m.token_limit = entry.value("token_limit", 0);
			if (!chat_identifier(m.id, 200, true) || !chat_label_valid(m.label) ||
			    !model_ids.insert(m.id).second ||
			    (!m.reasoning.empty() && m.reasoning != "minimal" &&
			     m.reasoning != "none" && m.reasoning != "low" &&
			     m.reasoning != "medium" && m.reasoning != "high") ||
			    (m.token_field.empty() ? m.token_limit != 0 :
			     ((m.token_field != "max_tokens" && m.token_field != "max_completion_tokens") ||
			      m.token_limit < 32 || m.token_limit > 4096)))
				throw TranslationError("Invalid compatible model or request options");
			p.models.push_back(std::move(m));
		}
		profiles.push_back(std::move(p));
	}
	return profiles;
}
inline nlohmann::json make_chat_translation_request(
	const ChatModel &m, const std::string &instructions, const std::string &previous,
	const std::string &card, const std::string &text)
{
	// Reuse the bounded reference encoding. Only messages are sent.
	const auto reference = make_openai_translation_request(m.id, instructions, previous,
							     card, text, false, "auto");
	nlohmann::json request = {
		{"model", m.id}, {"stream", false},
		{"messages", nlohmann::json::array({
			{{"role", "system"}, {"content", instructions}},
			{{"role", "user"}, {"content", reference.at("input").at(0).at("content")}}
		})}};
	if (!m.reasoning.empty())
		request["reasoning_effort"] = m.reasoning;
	if (!m.token_field.empty())
		request[m.token_field] = m.token_limit;
	return request;
}
inline std::string chat_translation(const nlohmann::json &result)
{
	try {
		const auto &choices = result.at("choices");
		if (!choices.is_array() || choices.size() != 1 ||
		    choices.at(0).at("finish_reason") != "stop")
			throw TranslationError("Compatible response incomplete or not a final text answer");
		const auto &msg = choices.at(0).at("message");
		if (msg.at("role") != "assistant" ||
		    (msg.contains("refusal") && !msg.at("refusal").is_null() &&
		     msg.at("refusal") != "") ||
		    (msg.contains("tool_calls") && !msg.at("tool_calls").is_null() &&
		     !msg.at("tool_calls").empty()) ||
		    (msg.contains("function_call") && !msg.at("function_call").is_null()))
			throw TranslationError("Compatible response refused or requested a tool");
		auto text = msg.at("content").get<std::string>();
		const auto start = text.find_first_not_of(" \r\n\t");
		if (start == std::string::npos || text.size() > 8192 ||
		    text.find('\0') != std::string::npos)
			throw TranslationError("Empty or oversized compatible translation");
		return text.substr(start, text.find_last_not_of(" \r\n\t") - start + 1);
	} catch (const nlohmann::json::exception &) {
		throw TranslationError("Malformed compatible Chat Completions response");
	}
}
} // namespace localvocal
