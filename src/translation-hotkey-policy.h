#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <cstring>
#include <string>
#include <vector>

namespace localvocal {

// One global epoch encodes the cloud gate (odd = paused). Every actual transition
// invalidates the captured audio epoch; repeated selection is idempotent.
inline bool pause_epoch_is_paused(uint64_t epoch) noexcept { return (epoch & 1U) != 0; }
inline bool cloud_audio_epoch_matches(uint64_t captured, uint64_t current) noexcept
{
	return captured == current && !pause_epoch_is_paused(current);
}
// F7 gates only the ASR copy of audio for cloud-enabled filters. Local-only
// filters keep processing, even while the global cloud pause epoch is odd.
inline bool asr_audio_admitted(bool cloud_enabled, uint64_t epoch) noexcept
{
	return !cloud_enabled || !pause_epoch_is_paused(epoch);
}
inline bool asr_batch_allowed(bool cloud_enabled, uint64_t captured_epoch,
			      uint64_t current_epoch, uint64_t captured_generation,
			      uint64_t current_generation, bool reset_pending) noexcept
{
	return !reset_pending && captured_generation == current_generation &&
	       (!cloud_enabled || cloud_audio_epoch_matches(captured_epoch, current_epoch));
}
// Worker-owned marker. Report each first-resume milestone once per running
// cloud epoch, never for initial startup, paused or local-only processing.
inline bool asr_resume_milestone_due(bool cloud_enabled, uint64_t epoch,
				    uint64_t &last_epoch) noexcept
{
	if (!cloud_enabled || epoch == 0 || pause_epoch_is_paused(epoch) || last_epoch == epoch)
		return false;
	last_epoch = epoch;
	return true;
}
// Candidate policy: two minutes covers a short Scripture interruption without
// keeping stale discourse across a service break. No extra operator control.
class PauseContextWindow {
public:
	using Clock = std::chrono::steady_clock;
	static constexpr auto maximum_pause = std::chrono::seconds(120);
	void invalidate() noexcept { started_.reset(); }
	void begin(Clock::time_point now, bool eligible) noexcept
	{
		if (!eligible)
			invalidate();
		else if (!started_)
			started_ = now;
	}
	bool expired(Clock::time_point now) const noexcept
	{
		return started_ && (now < *started_ || now - *started_ >= maximum_pause);
	}
	bool resume(Clock::time_point now, bool eligible) noexcept
	{
		const bool keep = eligible && started_ && !expired(now);
		invalidate();
		return keep;
	}
private:
	std::optional<Clock::time_point> started_;
};

// Runtime pause is independent from mic mute, filter enablement and model lifetime.
inline bool cloud_submission_allowed(bool cloud_enabled, bool paused, bool nonempty_input)
{
	return cloud_enabled && !paused && nonempty_input;
}

// Manage only text selected as a live cloud output, and the known church
// shared-overlay parent items. Never hide microphone, camera or PPT sources.
inline bool manage_cloud_caption_item(const char *scene, const char *item,
					const std::vector<std::string> &outputs)
{
	if (!scene || !item)
		return false;
	if (std::find(outputs.begin(), outputs.end(), item) != outputs.end())
		return true;
	const bool shared_english = std::find(outputs.begin(), outputs.end(),
						"English Subtitles") != outputs.end();
	return shared_english && std::strcmp(item, "Subtitles Overlay") == 0 &&
	       (std::strcmp(scene, "Sanctuary") == 0 ||
		std::strcmp(scene, "Youtube Stream") == 0);
}

} // namespace localvocal
