#pragma once

#include "caption-audit-types.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <regex>
#include <thread>
#include <utility>

namespace localvocal {

inline nlohmann::json caption_audit_json(const CaptionAuditEvent &e)
{
	using nlohmann::json;
	json j = {{"schema", 1}, {"event", e.kind}, {"unix_ms", e.unix_ms},
		  {"monotonic_ms", e.monotonic_ms}, {"filter_instance", e.filter_instance},
		  {"sequence", e.sequence}, {"generation", e.generation}, {"age_ms", e.age_ms}};
	if (e.source) {
		const auto &s = *e.source;
		j["provider"] = s.provider;
		if (!s.model.empty())
			j["model"] = s.model;
		if (!s.profile.empty())
			j["profile"] = s.profile;
		j["source_language"] = s.source_language;
		j["target_language"] = s.target_language;
		j["destination"] = s.destination;
		if (!s.filter_name.empty())
			j["filter_name"] = s.filter_name;
		j["whisper_text"] = s.whisper_text;
		j["source_text"] = s.source_text;
		j["source_truncated"] = s.truncated;
		if (s.asr_inference_ms >= 0)
			j["asr_inference_ms"] = s.asr_inference_ms;
		if (s.asr_audio_ms >= 0)
			j["asr_audio_ms"] = s.asr_audio_ms;
		if (s.asr_source_span_ms >= 0)
			j["asr_source_span_ms"] = s.asr_source_span_ms;
		j["presentation"] = {{"readable", s.readable}, {"adaptive_grouping", s.grouping},
			{"line_chars", s.line_chars}, {"cps", s.cps}, {"min_dwell_ms", s.min_dwell_ms},
			{"max_dwell_ms", s.max_dwell_ms}, {"max_age_ms", s.max_age_ms}};
	}
	if (!e.text.empty())
		j["text"] = e.text;
	if (e.truncated)
		j["text_truncated"] = true;
	if (!e.members.empty())
		j["members"] = e.members;
	if (e.queue_ms >= 0)
		j["queue_ms"] = e.queue_ms;
	if (e.translation_ms >= 0) {
		j["translation_ms"] = e.translation_ms;
		j["cached"] = e.cached;
	}
	if (e.runtime_count)
		j["runtime_count"] = *e.runtime_count;
	if (e.page_index >= 0) {
		j["page_index"] = e.page_index;
		j["presentation_id"] = std::to_string(e.filter_instance) + ":" +
			std::to_string(e.generation) + ":" + std::to_string(e.sequence) +
			":" + std::to_string(e.page_index);
	}
	if (e.page_count >= 0)
		j["page_count"] = e.page_count;
	if (e.planned_dwell_ms >= 0)
		j["planned_dwell_ms"] = e.planned_dwell_ms;
	if (e.elapsed_dwell_ms >= 0)
		j["elapsed_dwell_ms"] = e.elapsed_dwell_ms;
	json usage = json::object();
	if (e.usage.input_tokens)
		usage["input_tokens"] = *e.usage.input_tokens;
	if (e.usage.output_tokens)
		usage["output_tokens"] = *e.usage.output_tokens;
	if (e.usage.cached_input_tokens)
		usage["cached_input_tokens"] = *e.usage.cached_input_tokens;
	if (e.usage.estimated_nano_usd)
		usage["estimated_nano_usd"] = *e.usage.estimated_nano_usd;
	if (!usage.empty())
		j["usage"] = std::move(usage);
	if (e.usage.failure)
		j["failure_category"] = e.usage.failure;
	return j;
}

// Retention is restricted to the logger's own exact filenames in its own
// directory. Never follow symlinks or remove other files.
inline bool is_caption_audit_filename(const std::string &name)
{
	static const std::regex pattern(R"(^localvocal-audit-[0-9]{10,17}-[0-9a-f]{16}\.jsonl$)");
	return std::regex_match(name, pattern);
}
inline void prune_caption_audits(const std::filesystem::path &directory, unsigned days)
{
	namespace fs = std::filesystem;
	std::error_code ec;
	const auto cutoff = fs::file_time_type::clock::now() -
		std::chrono::hours(24 * static_cast<int>(std::clamp(days, 1u, 90u)));
	for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code item_ec;
		const auto status = it->symlink_status(item_ec);
		if (item_ec || !fs::is_regular_file(status) ||
		    !is_caption_audit_filename(it->path().filename().u8string()))
			continue;
		const auto modified = it->last_write_time(item_ec);
		if (!item_ec && modified < cutoff)
			fs::remove(it->path(), item_ec);
	}
}

// One writer per OBS process. Producers only enqueue bounded memory objects;
// serialization, retention, file opens, writes and flushes happen on the
// dedicated writer thread, never on inference, network or presentation.
class CaptionAuditWriter final : public CaptionAuditSink {
public:
	using Notice = std::function<void(const char *)>;
	static constexpr size_t kQueueCapacity = 512;
	static constexpr uint64_t kFileLimit = 64ULL * 1024 * 1024;

	CaptionAuditWriter(std::filesystem::path directory, unsigned days, Notice notice = {},
			   std::string revision = "unknown")
		: directory_(std::move(directory)), days_(std::clamp(days, 1u, 90u)),
		  notice_(std::move(notice)), revision_(std::move(revision)), worker_([this] { run(); })
	{}
	~CaptionAuditWriter() override { stop(); }
	CaptionAuditWriter(const CaptionAuditWriter &) = delete;
	CaptionAuditWriter &operator=(const CaptionAuditWriter &) = delete;

	void enqueue(CaptionAuditEvent event) noexcept override
	{
		try {
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if (stopping_ || failed_ || queue_.size() >= kQueueCapacity) {
					note_drop();
					return;
				}
				queue_.push_back(std::move(event));
			}
			cv_.notify_one();
		} catch (...) {
			note_drop();
		}
	}
	void note_drop() noexcept override { dropped_.fetch_add(1); }
	uint64_t dropped() const noexcept { return dropped_.load(); }
	bool failed() const noexcept { return failed_.load(); }
	unsigned retention_days() const noexcept { return days_; }
	void stop()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			stopping_ = true;
		}
		cv_.notify_one();
		if (worker_.joinable())
			worker_.join();
	}

private:
	void notice(const char *message) noexcept
	{
		try {
			if (notice_)
				notice_(message);
		} catch (...) {}
	}
	void run() noexcept
	{
		namespace fs = std::filesystem;
		using nlohmann::json;
		try {
			std::error_code ec;
			fs::create_directories(directory_, ec);
			if (ec || !fs::is_directory(fs::symlink_status(directory_)))
				throw std::runtime_error("Invalid audit directory");
#ifndef _WIN32
			// POSIX audit files are private to the current account.
			fs::permissions(directory_, fs::perms::owner_all, fs::perm_options::replace);
#endif
			prune_caption_audits(directory_, days_);
			std::random_device random;
			static constexpr char hex[] = "0123456789abcdef";
			std::string suffix;
			for (size_t i = 0; i < 16; ++i)
				suffix += hex[random() & 15u];
			const auto filename = "localvocal-audit-" + std::to_string(audit_unix_ms()) +
				"-" + suffix + ".jsonl";
			const auto file = directory_ / filename;
			if (fs::exists(fs::symlink_status(file)))
				throw std::runtime_error("Audit filename collision");
			std::ofstream out(file, std::ios::binary | std::ios::out);
			if (!out)
				throw std::runtime_error("Cannot open audit file");
#ifndef _WIN32
			fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write,
					fs::perm_options::replace);
#endif
			uint64_t bytes = 0;
			const auto write = [&](const json &j, bool reserve = true) {
				const auto line = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
				const uint64_t limit = kFileLimit - (reserve ? 4096ULL : 0ULL);
				if (bytes > limit || line.size() > limit - bytes)
					return false;
				out.write(line.data(), static_cast<std::streamsize>(line.size()));
				out.flush(); // preserve service evidence even if OBS exits unexpectedly
				if (!out)
					throw std::runtime_error("Audit write failed");
				bytes += static_cast<uint64_t>(line.size());
				return true;
			};
			write({{"schema", 1}, {"event", "session_start"}, {"unix_ms", audit_unix_ms()},
			       {"retention_days", days_}, {"file_limit_bytes", kFileLimit},
			       {"build_revision", revision_}});
			notice("LocalVocal translation audit started (local JSONL)");
			uint64_t reported = 0;
			bool full = false;
			for (;;) {
				CaptionAuditEvent event;
				{
					std::unique_lock<std::mutex> lock(mutex_);
					cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
					if (queue_.empty() && stopping_)
						break;
					event = std::move(queue_.front());
					queue_.pop_front();
				}
				const auto lost = dropped_.load();
				if (lost != reported) {
					if (!write({{"schema", 1}, {"event", "audit_gap"},
						    {"unix_ms", audit_unix_ms()}, {"dropped_total", lost}})) {
						full = true;
						note_drop();
						break;
					}
					reported = lost;
					notice("LocalVocal translation audit dropped events (see audit_gap)");
				}
				if (!write(caption_audit_json(event))) {
					full = true;
					note_drop();
					break;
				}
			}
			if (full) {
				failed_ = true;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					dropped_.fetch_add(static_cast<uint64_t>(queue_.size()));
					queue_.clear();
				}
				write({{"schema", 1}, {"event", "file_limit_reached"},
				       {"unix_ms", audit_unix_ms()}, {"dropped_total", dropped_.load()}}, false);
				notice("LocalVocal translation audit reached 64 MiB; capture disabled for this session");
			}
			write({{"schema", 1}, {"event", "session_end"}, {"unix_ms", audit_unix_ms()},
			       {"dropped_total", dropped_.load()}, {"complete", !full && dropped_.load() == 0}},
			      false);
		} catch (...) {
			failed_ = true;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				dropped_.fetch_add(static_cast<uint64_t>(queue_.size()));
				queue_.clear();
			}
			notice("LocalVocal translation audit I/O failed; translation continues; file may be incomplete");
		}
	}

	std::filesystem::path directory_;
	const unsigned days_;
	Notice notice_;
	const std::string revision_;
	std::mutex mutex_;
	std::condition_variable cv_;
	std::deque<CaptionAuditEvent> queue_;
	std::atomic<uint64_t> dropped_{0};
	std::atomic<bool> failed_{false};
	bool stopping_ = false;
	std::thread worker_;
};

} // namespace localvocal
