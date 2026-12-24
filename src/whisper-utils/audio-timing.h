#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace localvocal {
constexpr uint64_t ns_per_second = 1000000000ULL;
constexpr uint64_t ns_per_ms = 1000000ULL;
inline uint64_t saturating_add(uint64_t a, uint64_t b) noexcept
{
	return b > (std::numeric_limits<uint64_t>::max)() - a ?
		(std::numeric_limits<uint64_t>::max)() : a + b;
}
inline uint64_t frames_to_ns(uint64_t frames, uint32_t rate) noexcept
{
	if (!rate)
		return 0;
	const auto whole = frames / rate;
	if (whole > (std::numeric_limits<uint64_t>::max)() / ns_per_second)
		return (std::numeric_limits<uint64_t>::max)();
	return saturating_add(whole * ns_per_second,
			      (frames % rate) * ns_per_second / rate);
}
inline uint64_t steady_now_ns() noexcept
{
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}
struct AudioSpan {
	uint64_t start = 0, end = 0;
};
inline std::optional<uint64_t> ordered_duration(uint64_t start, uint64_t end) noexcept
{
	if (end < start)
		return std::nullopt;
	return end - start;
}
inline uint64_t partial_elapsed(uint64_t start, uint64_t end, uint64_t last_partial) noexcept
{
	return ordered_duration((std::max)(start, last_partial), end).value_or(0);
}
// Normalize OBS source timestamps to a recording/session-relative sample clock.
// A 100 ms tolerance avoids treating small timestamp jitter as a lost audio interval.
// A source timestamp reversal or large jump starts a new contiguous audio epoch.
class AudioPacketClock {
public:
	void reset(uint64_t now) noexcept { *this = {}; origin_ = now; }
	void break_continuity() noexcept { anchored_ = false; }
	struct Packet {
		AudioSpan span;
		bool discontinuity;
	};
	Packet observe(uint64_t raw, uint64_t receipt, uint32_t frames, uint32_t rate) noexcept
	{
		const auto expected = saturating_add(raw_anchor_, frames_to_ns(frames_, rate_));
		const auto delta = raw >= expected ? raw - expected : expected - raw;
		const bool gap = anchored_ && (rate != rate_ || raw < last_raw_ || delta > 100 * ns_per_ms);
		if (!anchored_ || gap) {
			offset_anchor_ = (std::max)(last_end_, ordered_duration(origin_, receipt).value_or(0));
			raw_anchor_ = raw;
			frames_ = 0;
			rate_ = rate;
			anchored_ = true;
		}
		const auto start = saturating_add(offset_anchor_, frames_to_ns(frames_, rate_));
		frames_ = saturating_add(frames_, frames);
		last_end_ = saturating_add(offset_anchor_, frames_to_ns(frames_, rate_));
		last_raw_ = raw;
		return {{start, last_end_}, gap};
	}
private:
	uint64_t origin_ = steady_now_ns(), raw_anchor_ = 0, offset_anchor_ = 0;
	uint64_t frames_ = 0, last_raw_ = 0, last_end_ = 0;
	uint32_t rate_ = 0;
	bool anchored_ = false;
};
// Drop only complete oldest packets, irrespective of recognition/caption mode.
// The caller supplies a checked removal of paired metadata and all PCM channels.
// A failed removal signals a corrupt queue that the caller must discard/reset.
enum class AudioBacklogResult { unchanged, trimmed, inconsistent };
template <typename DropOldest>
AudioBacklogResult trim_audio_backlog(uint64_t queued_frames, uint32_t sample_rate,
                                      DropOldest drop_oldest)
{
	const uint64_t limit = static_cast<uint64_t>(sample_rate) * 10;
	bool trimmed = false;
	while (queued_frames > limit) {
		const auto dropped = drop_oldest(queued_frames);
		if (!dropped || dropped > queued_frames)
			return AudioBacklogResult::inconsistent;
		queued_frames -= dropped;
		trimmed = true;
	}
	return trimmed ? AudioBacklogResult::trimmed : AudioBacklogResult::unchanged;
}
// A batch owns only metadata for packets actually accepted by the PCM copy.
// The caller pushes the rejected packet back; it must not influence the span.
struct AudioPacketBatch {
	uint64_t frames = 0;
	AudioSpan span;
	bool append(uint64_t start, uint32_t count, uint32_t rate, uint64_t limit) noexcept
	{
		if (!count || frames > limit || count > limit - frames)
			return false;
		if (!frames)
			span.start = start;
		frames += count;
		span.end = saturating_add(start, frames_to_ns(count, rate));
		return true;
	}
};
// A continuous resampler stream has a single output-sample origin. Delayed output
// samples and retained sub-window samples are part of the same timeline. Reset
// the resampler AND this cursor together at discontinuities.
class ResampledSampleClock {
public:
	void reset() noexcept { *this = {}; }
	void append(uint64_t first_input_ns, uint64_t frames) noexcept
	{
		if (!anchored_) {
			anchor_ = first_input_ns;
			anchored_ = true;
		}
		produced_ = saturating_add(produced_, frames);
	}
	std::optional<AudioSpan> consume(uint64_t frames, uint32_t rate) noexcept
	{
		if (!anchored_ || frames > produced_ - consumed_)
			return std::nullopt;
		const auto start = saturating_add(anchor_, frames_to_ns(consumed_, rate));
		consumed_ += frames;
		return AudioSpan{start, saturating_add(anchor_, frames_to_ns(consumed_, rate))};
	}
private:
	uint64_t anchor_ = 0, produced_ = 0, consumed_ = 0;
	bool anchored_ = false;
};
inline AudioSpan speech_span(uint64_t batch_start_ns, uint64_t first_frame,
			     uint64_t end_frame, uint32_t rate,
			     std::optional<uint64_t> continued_start_ms = {}) noexcept
{
	const auto start = saturating_add(batch_start_ns, frames_to_ns(first_frame, rate)) / ns_per_ms;
	const auto end = saturating_add(batch_start_ns, frames_to_ns(end_frame, rate)) / ns_per_ms;
	return {continued_start_ms.value_or(start), end};
}
// Clip a wall-clock output cue to the actual output lifetime without subtracting
// from a reversed range or emitting a zero-length cue.
inline std::optional<AudioSpan> output_cue(uint64_t end, uint64_t duration,
					   uint64_t output_start) noexcept
{
	if (!duration || end <= output_start)
		return std::nullopt;
	const auto start = end >= duration ? end - duration : 0;
	const auto clipped = (std::max)(start, output_start);
	if (clipped >= end)
		return std::nullopt;
	return AudioSpan{clipped - output_start, end - clipped};
}
} // namespace localvocal
