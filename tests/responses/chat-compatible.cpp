#include "../../src/translation/cloud-translation/chat-compatible-contract.h"
#include <iostream>
#include <stdexcept>
using nlohmann::json;
using namespace localvocal;
void check(bool ok, const char *why)
{
	if (!ok)
		throw std::runtime_error(why);
}
int main()
{
	try {
		const auto profiles = parse_chat_catalog(json::parse(initial_chat_catalog_json()));
		check(profiles.size() == 1 && profiles[0].models.size() == 2, "seed both Flash-Lite models");
		const auto &p = profiles.front();
		check(p.models[0].id == "gemini-3.1-flash-lite", "economy default");
		check(p.models[1].id == "gemini-3.5-flash-lite", "newer candidate");
		auto changed = p;
		changed.endpoint = "https://other.example/v1/chat/completions";
		check(chat_key_setting(p) != chat_key_setting(changed), "endpoint change isolates key");
		check(!chat_endpoint_valid("https://good.example@bad.example/chat/completions"), "reject userinfo");
		check(!chat_endpoint_valid("http://remote.example/v1/chat/completions"), "reject remote HTTP");
		check(!chat_endpoint_valid("http://localhost.evil.example/v1/chat/completions"), "reject loopback lookalike");
		check(!chat_endpoint_valid("https://example.com/chat/completions?key=secret"), "reject query secrets");
		check(chat_endpoint_valid("http://127.0.0.1:11434/v1/chat/completions"), "loopback permitted");
		check(!chat_key_valid("http://localhost:1234/v1/chat/completions", "secret"), "no plaintext secret");
		check(!chat_key_valid(p.endpoint, "bad\r\nheader"), "reject header injection");
		const auto r = make_chat_translation_request(p.models[0], "Translate only new", "previous", "card", "new");
		check(r.at("model") == p.models[0].id && r.at("stream") == false, "exact model, nonstreaming");
		check(r.at("messages").at(0).at("role") == "system", "system prompt");
		const auto input = r.at("messages").at(1).at("content").get<std::string>();
		check(input.find("SERMON_CONTEXT_CARD") != std::string::npos &&
		      input.find("CONTEXT_SOURCE") != std::string::npos &&
		      input.find("NEW_SOURCE_TEXT") != std::string::npos, "bounded context separation");
		check(!r.contains("store") && !r.contains("reasoning") && !r.contains("input"),
		      "no Responses-only fields");
		check(r.at("reasoning_effort") == "minimal" && r.at("max_tokens") == 768, "model options");
		check(!make_chat_translation_request(p.models[1], "sys", "", "", "new").contains("reasoning_effort"),
		      "omit optional reasoning for provider default");
		json good = {{"choices", json::array({{{"finish_reason", "stop"},
			{"message", {{"role", "assistant"}, {"content", " Amen. "}, {"reasoning_content", "hidden"}}}}})}};
		check(chat_translation(good) == "Amen.", "final content only");
		for (const std::string reason : {"length", "content_filter", "tool_calls"}) {
			auto bad = good;
			bad["choices"][0]["finish_reason"] = reason;
			bool rejected = false;
			try { (void)chat_translation(bad); } catch (const TranslationError &) { rejected = true; }
			check(rejected, "reject incomplete or blocked output");
		}
		std::cout << "Compatible Chat Completions contracts passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
