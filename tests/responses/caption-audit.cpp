#include "../../src/captions/caption-audit-jsonl.h"
#include <iostream>
#include <stdexcept>
#include <iterator>

using namespace localvocal;
using nlohmann::json;
namespace fs = std::filesystem;
void check(bool ok, const char *label)
{
	if (!ok)
		throw std::runtime_error(label);
}
int main()
{
	const auto directory = fs::temp_directory_path() /
		("localvocal-audit-test-" + std::to_string(audit_unix_ms()));
	try {
		fs::create_directories(directory);
		// A stale owned audit is pruned; arbitrary user files are not.
		const auto old = directory / "localvocal-audit-1700000000000-0123456789abcdef.jsonl";
		const auto unrelated = directory / "keep.jsonl";
		{ std::ofstream f(old); f << "old"; }
		{ std::ofstream f(unrelated); f << "keep"; }
		const auto stale = fs::file_time_type::clock::now() - std::chrono::hours(48);
		fs::last_write_time(old, stale);
		fs::last_write_time(unrelated, stale);

		const std::string revision(40, 'a');
		auto writer = std::make_shared<CaptionAuditWriter>(directory, 1, CaptionAuditWriter::Notice{}, revision);
		auto source = std::make_shared<CaptionAuditSource>();
		source->filter_instance = 7;
		source->provider = "compatible";
		source->model = "gemini-test";
		source->whisper_text = "안녕하세요";
		source->source_text = "안녕하세요";
		source->asr_inference_ms = 320;
		source->asr_audio_ms = 980;
		source->asr_source_span_ms = 1050;
		source->filter_name = "Test filter";
		CaptionAuditTrace trace{writer, source, std::make_shared<CaptionAuditUsage>()};
		const auto start = std::chrono::steady_clock::now();
		emit_caption_audit(trace, "submitted", 9, 2, start, {}, true);
		trace.usage->input_tokens = 81;
		trace.usage->output_tokens = 5;
		emit_caption_audit(trace, "translation_completed", 9, 2, start,
				   "Hello \"church\"\nFriends", false, nullptr, 10, 20, false, true);
		const std::vector<uint64_t> members{9, 10};
		emit_caption_audit(trace, "page_source_updated", 9, 2, start, "Hello. Amen.",
				   false, &members, -1, -1, false, false, 0, 1, 1500);
		emit_caption_runtime_audit(writer, "audio_backlog_drop", 7, 3, 2);
		writer->stop();
		check(!writer->failed() && writer->dropped() == 0, "writer completes without loss");
		check(!fs::exists(old) && fs::exists(unrelated), "retention only owned filenames");
		std::vector<json> records;
		for (const auto &entry : fs::directory_iterator(directory)) {
			if (!is_caption_audit_filename(entry.path().filename().u8string()))
				continue;
			std::ifstream in(entry.path(), std::ios::binary);
			for (std::string line; std::getline(in, line);)
				records.push_back(json::parse(line));
		}
		check(records.size() == 6, "one session file with start, four events and end");
		check(records[0].at("build_revision") == revision, "compiled revision in session header");
		check(records[1].at("whisper_text") == "안녕하세요" &&
		      records[1].at("asr_inference_ms") == 320 && records[1].at("asr_audio_ms") == 980 &&
		      records[1].at("asr_source_span_ms") == 1050 && records[1].at("filter_name") == "Test filter",
		      "source and independent ASR timing");
		check(records[2].at("text") == "Hello \"church\"\nFriends" &&
		      records[2].at("usage").at("input_tokens") == 81, "JSON escaping and usage");
		check(records[3].at("members") == json::array({9, 10}) &&
		      records[3].at("presentation_id") == "7:2:9:0", "group membership and stable page identity");
		check(records[4].at("event") == "audio_backlog_drop" && records[4].at("runtime_count") == 2 &&
		      !records[4].contains("source_text"), "non-content backlog event");
		check(records[5].at("complete") == true, "complete close");
		check(!records[1].contains("api_key") && !records[2].contains("source_text"),
		      "allowlisted schema, no repeated source");
		CaptionAuditTrace disabled;
		emit_caption_audit(disabled, "submitted", 1, 1, start, "not written", true);
		bool truncated = false;
		check(audit_bounded_text("안녕", 4, truncated) == "안" && truncated,
		      "UTF-8 truncation preserves character");
		fs::remove_all(directory);
		std::cout << "Caption audit JSONL contract passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::error_code ec;
		fs::remove_all(directory, ec);
		std::cerr << e.what() << '\n';
		return 1;
	}
}
