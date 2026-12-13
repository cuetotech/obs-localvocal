#include "../../src/suppression-rules.h"

#include <iostream>
#include <stdexcept>
#include <utility>

void check(bool condition, const char *message)
{
	if (!condition)
		throw std::runtime_error(message);
}

int main()
{
	using namespace localvocal;
	const SuppressionRules saved{
		{R"((?i)^\s*\*?(music\|음악)\*?\s*$)", ""},
		{R"(^\s*\*?(music|음악)\*?\s*$)", ""},
		{"[", ""},
		{R"(^\s*시청해\s*주셔서\s*감사합니다[.!…\s]*$)", ""},
		{"", "must not match empty draft"},
		{"(hello)", "$1 world"},
		{"world", "church"}
	};
	std::vector<std::size_t> invalid;
	auto compiled = compile_suppression_rules(saved, [&](std::size_t row, const char *) {
		invalid.push_back(row);
	});
	check(invalid == std::vector<std::size_t>{1, 3}, "invalid rules are isolated");
	check(compiled.size() == 4, "valid rules compiled; blank row ignored");
	std::size_t runtime_errors = 0;
	auto apply = [&](std::string input) {
		apply_suppression_rules(input, compiled, [&](std::size_t, const char *) {
			++runtime_errors;
		});
		return input;
	};
	check(apply("*Music*").empty(), "case-insensitive English music suppression");
	check(apply("음악").empty(), "Korean music suppression");
	check(apply("시청해 주셔서 감사합니다!").empty(), "Korean hallucination suppressed");
	check(apply("music|음악") == "music|음악", "alternation is not a literal pipe");
	check(apply("We worship together.") == "We worship together.", "unrelated speech preserved");
	check(apply("Hello") == "Hello church", "replacement groups and rule order preserved");
	check(runtime_errors == 0, "invalid syntax never reaches match path");
	compiled = compile_suppression_rules({}, [](std::size_t, const char *) {
		throw std::runtime_error("empty rules must not fail");
	});
	check(apply("Hello") == "Hello", "clearing rules clears compiled state");
	std::cout << "suppression regex regression passed\n";
}
