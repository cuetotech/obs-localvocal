#ifndef LOCALVOCAL_SUPPRESSION_RULES_H
#define LOCALVOCAL_SUPPRESSION_RULES_H

#include <cstddef>
#include <exception>
#include <regex>
#include <string>
#include <tuple>
#include <vector>

namespace localvocal {

using SuppressionRules = std::vector<std::tuple<std::string, std::string>>;

struct CompiledSuppressionRule {
	std::size_t row;
	std::regex pattern;
	std::string replacement;
	bool enabled = true;
};

using CompiledSuppressionRules = std::vector<CompiledSuppressionRule>;

// Keep raw saved rules separately so invalid entries remain editable.
// Empty draft rows are not executable rules.
template<typename Report>
CompiledSuppressionRules compile_suppression_rules(const SuppressionRules &rules, Report report)
{
	CompiledSuppressionRules compiled;
	for (std::size_t i = 0; i < rules.size(); ++i) {
		const auto &pattern = std::get<0>(rules[i]);
		if (pattern.empty())
			continue;
		try {
			compiled.push_back({i + 1,
				std::regex(pattern, std::regex_constants::ECMAScript |
						    std::regex_constants::icase),
				std::get<1>(rules[i]), true});
		} catch (const std::regex_error &e) {
			report(i + 1, e.what());
		}
	}
	return compiled;
}

// Matching can itself throw (e.g. regex complexity or stack limits).
// Quarantine the failed rule until the next rule-set edit; retain the text
// and continue applying the other valid rules in their original order.
template<typename Report>
void apply_suppression_rules(std::string &text, CompiledSuppressionRules &rules, Report report)
{
	for (auto &rule : rules) {
		if (!rule.enabled)
			continue;
		try {
			text = std::regex_replace(text, rule.pattern, rule.replacement);
		} catch (const std::exception &e) {
			rule.enabled = false;
			report(rule.row, e.what());
		}
	}
}

} // namespace localvocal

#endif
