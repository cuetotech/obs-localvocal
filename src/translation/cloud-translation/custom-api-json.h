#pragma once

#include "ITranslator.h"

#include <nlohmann/json.hpp>

#include <string>

// Resolve a dot-separated Custom API response path and return its string value.
// Leading and trailing whitespace in the path is ignored.
// Throws TranslationError when the path is malformed, cannot be resolved, or
// resolves to a non-string JSON value.
std::string resolve_custom_api_response(const nlohmann::json &response,
					const std::string &response_json_path);

// Expand supported placeholders exactly once, escaping values for JSON strings.
// Unknown placeholders remain unchanged; replacement text is never rescanned.
std::string render_custom_api_body(const std::string &body_template, const std::string &text,
				   const std::string &target_lang, const std::string &source_lang);

// Parse the response without including potentially private response text in errors.
std::string parse_custom_api_response(const std::string &response_str,
				       const std::string &response_json_path);
