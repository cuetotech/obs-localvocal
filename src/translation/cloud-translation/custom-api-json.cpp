#include "custom-api-json.h"

#include <nlohmann/json.hpp>

#include <limits>
#include <sstream>
#include <vector>
#include <utility>

namespace {

using json = nlohmann::json;

// Strip whitespace that commonly sneaks in when the path is pasted into the settings field.
std::string trim_response_path(const std::string &response_json_path)
{
	const char *whitespace = " \t\r\n\f\v";
	const std::size_t first = response_json_path.find_first_not_of(whitespace);
	if (first == std::string::npos)
		return "";
	const std::size_t last = response_json_path.find_last_not_of(whitespace);
	return response_json_path.substr(first, last - first + 1);
}

std::vector<std::string> split_response_path(const std::string &response_json_path)
{
	if (response_json_path.empty())
		throw TranslationError("Failed to resolve response JSON path: path is empty");

	std::vector<std::string> segments;
	std::size_t segment_start = 0;
	while (segment_start <= response_json_path.size()) {
		const std::size_t separator = response_json_path.find('.', segment_start);
		const std::size_t segment_end =
			separator == std::string::npos ? response_json_path.size() : separator;
		if (segment_end == segment_start) {
			std::ostringstream message;
			message << "Failed to resolve response JSON path '" << response_json_path
				<< "': empty path segment at position " << segments.size();
			throw TranslationError(message.str());
		}

		segments.emplace_back(response_json_path, segment_start,
				      segment_end - segment_start);
		if (separator == std::string::npos)
			break;
		segment_start = separator + 1;
	}

	return segments;
}

std::size_t parse_array_index(const std::string &response_json_path, const std::string &segment)
{
	const std::size_t max_index = std::numeric_limits<std::size_t>::max();
	std::size_t index = 0;
	for (const char character : segment) {
		if (character < '0' || character > '9') {
			std::ostringstream message;
			message << "Failed to resolve response JSON path '" << response_json_path
				<< "': segment '" << segment << "' is not a valid array index";
			throw TranslationError(message.str());
		}

		const std::size_t digit = static_cast<std::size_t>(character - '0');
		if (index > (max_index - digit) / 10) {
			std::ostringstream message;
			message << "Failed to resolve response JSON path '" << response_json_path
				<< "': array index '" << segment << "' overflows size_t";
			throw TranslationError(message.str());
		}
		index = index * 10 + digit;
	}

	return index;
}

[[noreturn]] void throw_non_string_value_error(const std::string &response_json_path,
					       const json &value)
{
	std::ostringstream message;
	message << "Failed to resolve response JSON path '" << response_json_path
		<< "': resolved value is not a string (JSON type " << value.type_name() << ")";
	throw TranslationError(message.str());
}

} // namespace

std::string resolve_custom_api_response(const nlohmann::json &response,
					const std::string &configured_response_json_path)
{
	const std::string response_json_path = trim_response_path(configured_response_json_path);
	if (response_json_path.empty())
		throw TranslationError("Failed to resolve response JSON path: path is empty");

	// Preserve the existing behavior for a literal dotted key at the root. This runs
	// before the path is split so legacy keys with empty segments still resolve.
	if (response.is_object()) {
		const auto exact_match = response.find(response_json_path);
		if (exact_match != response.end()) {
			if (!exact_match->is_string())
				throw_non_string_value_error(response_json_path, *exact_match);
			return exact_match->get<std::string>();
		}
	}

	const auto segments = split_response_path(response_json_path);

	const json *current = &response;
	for (const std::string &segment : segments) {
		if (current->is_object()) {
			const auto member = current->find(segment);
			if (member == current->end()) {
				std::ostringstream message;
				message << "Failed to resolve response JSON path '"
					<< response_json_path << "': object key '" << segment
					<< "' was not found";
				throw TranslationError(message.str());
			}
			current = &*member;
			continue;
		}

		if (current->is_array()) {
			const std::size_t index = parse_array_index(response_json_path, segment);
			if (index >= current->size()) {
				std::ostringstream message;
				message << "Failed to resolve response JSON path '"
					<< response_json_path << "': array index " << index
					<< " is out of range (size " << current->size() << ")";
				throw TranslationError(message.str());
			}
			current = &(*current)[index];
			continue;
		}

		std::ostringstream message;
		message << "Failed to resolve response JSON path '" << response_json_path
			<< "': cannot traverse segment '" << segment << "' through JSON type '"
			<< current->type_name() << "'";
		throw TranslationError(message.str());
	}

	if (!current->is_string())
		throw_non_string_value_error(response_json_path, *current);

	return current->get<std::string>();
}

std::string render_custom_api_body(const std::string &body_template, const std::string &text,
				   const std::string &target_lang, const std::string &source_lang)
{
	// All supported placeholders represent string contents in the JSON template.
	const auto escape = [](const std::string &value) {
		const std::string encoded = json(value).dump();
		return encoded.substr(1, encoded.size() - 2);
	};
	const std::string sentence = escape(text);
	const std::string target = escape(target_lang);
	const std::string source = escape(source_lang);
	const std::pair<std::string, const std::string *> values[] = {
		{"{{sentence}}", &sentence},
		{"{{target_lang}}", &target},
		{"{{target_language}}", &target},
		{"{{source_lang}}", &source},
		{"{{source_language}}", &source},
	};
	std::string result;
	std::size_t pos = 0;
	while (pos < body_template.size()) {
		const std::size_t next = body_template.find("{{", pos);
		if (next == std::string::npos) {
			result.append(body_template, pos, std::string::npos);
			break;
		}
		result.append(body_template, pos, next - pos);
		pos = next;
		bool matched = false;
		for (const auto &pair : values) {
			if (body_template.compare(pos, pair.first.size(), pair.first) == 0) {
				result += *pair.second;
				pos += pair.first.size();
				matched = true;
				break;
			}
		}
		if (!matched) {
			result += body_template[pos++];
		}
	}
	return result;
}

std::string parse_custom_api_response(const std::string &response_str,
				       const std::string &response_json_path)
{
	try {
		return resolve_custom_api_response(json::parse(response_str), response_json_path);
	} catch (const json::exception &) {
		// Parser diagnostics can contain the original response text, including captions.
		throw TranslationError("JSON parsing error in custom API response");
	}
}
