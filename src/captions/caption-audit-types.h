#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace localvocal {

// Only these allowlisted fields reach the sink. Never pass CloudTranslatorConfig,
// cache keys, provider request/response bodies, credentials, or exception text.
struct CaptionAuditUsage {
	std::optional<uint64_t> input_tokens, output_tokens, cached_input_tokens, estimated_nano_usd;
	const char *failure = nullptr; // Static category, never provider error body.
};

constexpr size_t kAuditTextBytes = 16384;

inline std::string audit_bounded_text(std::string_view text, size_t limit, bool &truncated)
{
	size_t size = text.size();
	if (size > limit) {
		truncated = true;
		size = limit;
		while (size > 0 && (static_cast<unsigned char>(text[size]) & 0xc0) == 0x80)
			--size;
	}
	return std::string(text.substr(0, size));
}

struct CaptionAuditSource {
	uint64_t filter_instance = 0;
	std::string provider, model, profile, source_language, target_language, destination, filter_name;
	std::string whisper_text, source_text;
	int64_t asr_inference_ms = -1, asr_audio_ms = -1, asr_source_span_ms = -1;
	bool truncated = false;
	bool readable = false, grouping = false;
	uint64_t line_chars = 0, cps = 0;
	int64_t min_dwell_ms = -1, max_dwell_ms = -1, max_age_ms = -1;
};

struct CaptionAuditEvent {
	const char *kind = nullptr; // Static event name.
	uint64_t filter_instance = 0, sequence = 0, generation = 0;
	std::optional<uint64_t> runtime_count; // Non-content operational events only.
	int64_t unix_ms = 0, monotonic_ms = 0, age_ms = -1;
	int64_t queue_ms = -1, translation_ms = -1;
	int64_t page_index = -1, page_count = -1, planned_dwell_ms = -1, elapsed_dwell_ms = -1;
	bool cached = false, truncated = false;
	std::string text;
	std::vector<uint64_t> members;
	CaptionAuditUsage usage;
	std::shared_ptr<const CaptionAuditSource> source; // Only on submission/rejection.
};

class CaptionAuditSink {
public:
	virtual ~CaptionAuditSink() = default;
	virtual void enqueue(CaptionAuditEvent event) noexcept = 0;
	virtual void note_drop() noexcept = 0;
};

struct CaptionAuditTrace {
	std::shared_ptr<CaptionAuditSink> sink;
	std::shared_ptr<const CaptionAuditSource> source;
	// Only the one translation worker writes usage and reads it at completion.
	std::shared_ptr<CaptionAuditUsage> usage;
	explicit operator bool() const noexcept { return sink && source; }
};

inline int64_t audit_unix_ms() noexcept
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
}
inline int64_t audit_monotonic_ms() noexcept
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void emit_caption_audit(const CaptionAuditTrace &trace, const char *kind,
			       uint64_t sequence, uint64_t generation,
			       std::chrono::steady_clock::time_point submitted,
			       std::string_view text = {}, bool include_source = false,
			       const std::vector<uint64_t> *members = nullptr,
			       int64_t queue_ms = -1, int64_t translation_ms = -1,
			       bool cached = false, bool include_usage = false,
			       int64_t page_index = -1, int64_t page_count = -1,
			       int64_t planned_dwell_ms = -1, int64_t elapsed_dwell_ms = -1) noexcept
{
	if (!trace)
		return;
	try {
		CaptionAuditEvent e;
		e.kind = kind;
		e.filter_instance = trace.source->filter_instance;
		e.sequence = sequence;
		e.generation = generation;
		e.unix_ms = audit_unix_ms();
		e.monotonic_ms = audit_monotonic_ms();
		e.age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - submitted).count();
		e.queue_ms = queue_ms;
		e.translation_ms = translation_ms;
		e.cached = cached;
		e.page_index = page_index;
		e.page_count = page_count;
		e.planned_dwell_ms = planned_dwell_ms;
		e.elapsed_dwell_ms = elapsed_dwell_ms;
		e.text = audit_bounded_text(text, kAuditTextBytes, e.truncated);
		if (members)
			e.members = *members;
		if (include_source)
			e.source = trace.source;
		if (include_usage && !cached && trace.usage)
			e.usage = *trace.usage;
		trace.sink->enqueue(std::move(e));
	} catch (...) {
		trace.sink->note_drop();
	}
}
// Operational events remain provider-neutral and never include recognized text,
// credentials, model prompts or request bodies. A sequence of zero is not a caption.
inline void emit_caption_runtime_audit(const std::shared_ptr<CaptionAuditSink> &sink,
				       const char *kind, uint64_t filter_instance,
				       uint64_t generation, uint64_t count) noexcept
{
	if (!sink)
		return;
	try {
		CaptionAuditEvent e;
		e.kind = kind;
		e.filter_instance = filter_instance;
		e.generation = generation;
		e.unix_ms = audit_unix_ms();
		e.monotonic_ms = audit_monotonic_ms();
		e.runtime_count = count;
		sink->enqueue(std::move(e));
	} catch (...) {
		sink->note_drop();
	}
}
} // namespace localvocal
