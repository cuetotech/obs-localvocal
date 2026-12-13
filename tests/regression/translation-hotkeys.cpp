#include "../../src/translation-hotkey-policy.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

void check(bool value, const char *message)
{
	if (!value)
		throw std::runtime_error(message);
}

int main()
{
	using localvocal::cloud_submission_allowed;
	using localvocal::manage_cloud_caption_item;
	check(cloud_submission_allowed(true, false, true), "enabled provider may submit");
	check(!cloud_submission_allowed(true, true, true), "F7 prevents Google/OpenAI requests");
	check(!cloud_submission_allowed(false, false, true), "disabled provider stays disabled after F8");
	check(!cloud_submission_allowed(true, false, false), "empty utterance never submits");
	check(cloud_submission_allowed(true, false, true), "F8 resumes submitted utterances");
	using namespace std::chrono_literals;
	using localvocal::PauseContextWindow;
	PauseContextWindow window;
	const auto t = PauseContextWindow::Clock::time_point{};
	check(!window.resume(t, true), "no snapshot before F7");
	window.begin(t, true);
	check(window.resume(t + 30s, true), "short same-direction pause retains history");
	window.begin(t, true);
	window.begin(t + 100s, true);
	check(!window.resume(t + 120s, true), "repeated F7 cannot extend the maximum");
	window.begin(t, true);
	window.invalidate();
	check(!window.resume(t + 1s, true), "direction or settings reset invalidates context");
	window.begin(t, true);
	check(!window.resume(t + 1s, false), "inactive filter cannot restore history");
	window.begin(t, false);
	check(!window.resume(t + 1s, true), "no history retained by ineligible filter");
	window.begin(t, true);
	check(window.expired(t + 120s), "extended pause expires");
	check(localvocal::cloud_audio_epoch_matches(0, 0), "running audio can submit");
	check(!localvocal::cloud_audio_epoch_matches(1, 1), "paused audio cannot submit");
	check(!localvocal::cloud_audio_epoch_matches(1, 2), "paused audio cannot leak after resume");
	check(!localvocal::cloud_audio_epoch_matches(0, 2), "pre-pause in-flight ASR cannot submit after resume");
	check(localvocal::cloud_audio_epoch_matches(2, 2), "fresh post-resume audio can submit");
	using localvocal::asr_audio_admitted;
	using localvocal::asr_batch_allowed;
	check(asr_audio_admitted(true, 0), "running cloud ASR admits audio");
	check(!asr_audio_admitted(true, 1), "F7 drops cloud ASR input");
	check(asr_audio_admitted(true, 2), "F8 admits fresh audio");
	check(asr_audio_admitted(false, 1), "standalone transcription not paused");
	check(asr_batch_allowed(true, 0, 0, 4, 4, false), "current batch can decode");
	check(!asr_batch_allowed(true, 0, 1, 4, 4, false), "F7 invalidates copied PCM before flush");
	check(!asr_batch_allowed(true, 1, 1, 5, 5, false), "paused batch cannot decode");
	check(!asr_batch_allowed(true, 0, 2, 4, 4, false), "rapid F7/F8 invalidates old in-flight work");
	check(!asr_batch_allowed(true, 1, 2, 5, 5, false), "paused PCM cannot decode on F8");
	check(!asr_batch_allowed(true, 2, 2, 6, 6, true), "fresh PCM waits for reset");
	check(!asr_batch_allowed(true, 2, 2, 5, 6, false), "settings/discontinuity invalidates batch");
	check(asr_batch_allowed(true, 2, 2, 6, 6, false), "fresh resumed batch can decode after reset");
	check(asr_batch_allowed(false, 0, 1, 7, 7, false), "local-only worker ignores cloud epoch");
	check(!asr_batch_allowed(false, 0, 1, 7, 8, false), "local-only generation safety retained");
	for (uint64_t epoch = 2; epoch < 200; epoch += 2) {
		check(!asr_audio_admitted(true, epoch + 1), "repeated pause drops input");
		check(!asr_batch_allowed(true, epoch, epoch + 2, 9, 9, false),
		      "old in-flight result rejected across repeated rapid transitions");
		check(asr_batch_allowed(true, epoch + 2, epoch + 2, 10, 10, false),
		      "fresh batch accepted");
	}
	uint64_t last_milestone_epoch = 0;
	check(!localvocal::asr_resume_milestone_due(true, 0, last_milestone_epoch), "startup is not resume");
	check(!localvocal::asr_resume_milestone_due(true, 1, last_milestone_epoch), "paused milestone rejected");
	check(!localvocal::asr_resume_milestone_due(false, 2, last_milestone_epoch), "local-only milestone rejected");
	check(localvocal::asr_resume_milestone_due(true, 2, last_milestone_epoch), "first resumed milestone");
	check(!localvocal::asr_resume_milestone_due(true, 2, last_milestone_epoch), "only once per stage per epoch");
	check(localvocal::asr_resume_milestone_due(true, 4, last_milestone_epoch), "new resume gets its own milestone");
	const std::vector<std::string> english{"English Subtitles"};
	check(manage_cloud_caption_item("Subtitles Overlay", "English Subtitles", english),
	      "shared English text controlled");
	check(manage_cloud_caption_item("Sanctuary", "Subtitles Overlay", english),
	      "Sanctuary shared overlay controlled");
	check(manage_cloud_caption_item("Youtube Stream", "Subtitles Overlay", english),
	      "YouTube shared overlay controlled");
	check(!manage_cloud_caption_item("PowerPoint", "Subtitles Overlay", english),
	      "unrelated scene overlay untouched");
	check(!manage_cloud_caption_item("Youtube Stream", "Church Mic", english),
	      "microphone never affected");
	const std::vector<std::string> ab{"A-B Google English", "A-B OpenAI English"};
	check(manage_cloud_caption_item("Translation A-B", "A-B Google English", ab) &&
	      manage_cloud_caption_item("Translation A-B", "A-B OpenAI English", ab),
	      "A/B cloud destinations controlled together");
	check(!manage_cloud_caption_item("Sanctuary", "Subtitles Overlay", ab),
	      "A/B outputs do not alter production overlay");
	check(!manage_cloud_caption_item("Translation A-B", "English Subtitles", ab),
	      "unselected text source untouched");
	check(!manage_cloud_caption_item(nullptr, "A-B Google English", ab),
	      "missing scene is not a match");
	std::cout << "translation hotkey policy regression passed\n";
}
