#include "../../src/whisper-utils/audio-timing.h"
#include <deque>
#include <iostream>
#include <stdexcept>

using namespace localvocal;
static void check(bool ok, const char *message)
{
	if (!ok)
		throw std::runtime_error(message);
}
int main()
{
	try {
		for (uint32_t rate : {16000u, 44100u, 48000u, 96000u, 192000u}) {
			check(frames_to_ns(rate, rate) == ns_per_second, "one second");
			check(frames_to_ns(rate / 100, rate) == 10 * ns_per_ms, "10 ms conversion");
			check(frames_to_ns(static_cast<uint64_t>(rate) * 10, rate) == 10 * ns_per_second, "ten seconds");
		}
		// Simulate a stalled worker and unequal-size packets on two channels. At
		// the exact bound retain everything, then drop whole oldest packets only.
		std::deque<uint32_t> packets{480, 960, 478560};
		std::deque<uint64_t> timestamps{0, 10 * ns_per_ms, 30 * ns_per_ms};
		uint64_t left = 480000, right = 480000;
		auto drop = [&](uint64_t queued) -> uint64_t {
			if (packets.empty() || timestamps.empty() || packets.front() > queued ||
			    packets.front() > left || packets.front() > right)
				return 0;
			const auto n = packets.front();
			packets.pop_front();
			timestamps.pop_front();
			left -= n;
			right -= n;
			return n;
		};
		check(trim_audio_backlog(left, 48000, drop) == AudioBacklogResult::unchanged,
		      "exact backlog limit keeps all packets");
		packets.push_back(960);
		timestamps.push_back(10 * ns_per_second);
		left += 960;
		right += 960;
		check(trim_audio_backlog(left, 48000, drop) == AudioBacklogResult::trimmed,
		      "overload drops complete packets");
		check(left == 479520 && right == left && packets.size() == 2 &&
		      timestamps.size() == 2 && timestamps.front() == 30 * ns_per_ms,
		      "retained PCM and metadata aligned with remaining timestamp");
		check(trim_audio_backlog(480001, 48000, [](uint64_t) { return 0u; }) ==
		      AudioBacklogResult::inconsistent, "missing metadata requires reset");
		AudioPacketBatch batch;
		check(batch.append(0, 480, 48000, 960), "zero is valid start");
		check(batch.append(10 * ns_per_ms, 480, 48000, 960), "second packet");
		check(!batch.append(20 * ns_per_ms, 480, 48000, 960), "reject and push back");
		check(batch.span.start == 0 && batch.span.end == 20 * ns_per_ms && batch.frames == 960,
		      "rejected packet does not affect consumed span");
		AudioPacketClock packet_clock;
		packet_clock.reset(1000);
		auto p = packet_clock.observe(10000, 1000, 480, 48000);
		check(!p.discontinuity && p.span.start == 0 && p.span.end == 10 * ns_per_ms, "first packet");
		p = packet_clock.observe(10000 + 10 * ns_per_ms, 1000 + 12 * ns_per_ms, 480, 48000);
		check(!p.discontinuity && p.span.start == 10 * ns_per_ms && p.span.end == 20 * ns_per_ms, "contiguous");
		p = packet_clock.observe(10000, 1000 + 30 * ns_per_ms, 480, 48000);
		check(p.discontinuity && p.span.start == 30 * ns_per_ms, "reversed source reset");
		p = packet_clock.observe(10000 + ns_per_second, 1000 + ns_per_second, 480, 48000);
		check(p.discontinuity && p.span.start == ns_per_second, "forward discontinuity");
		packet_clock.break_continuity();
		p = packet_clock.observe(10, 1000 + 2 * ns_per_second, 480, 48000);
		check(!p.discontinuity && p.span.start == 2 * ns_per_second, "explicit reset keeps origin");
		packet_clock.reset(2000);
		p = packet_clock.observe(10, 2000, 480, 48000);
		check(p.span.start == 0, "new recording origin");
		ResampledSampleClock clock;
		clock.append(100 * ns_per_ms, 1600);
		auto a = clock.consume(1536, 16000);
		check(a && a->start == 100 * ns_per_ms && a->end == 196 * ns_per_ms, "first windows");
		clock.append(200 * ns_per_ms, 1600);
		a = clock.consume(1664, 16000);
		check(a && a->start == 196 * ns_per_ms && a->end == 300 * ns_per_ms, "retained samples");
		check(!clock.consume(1, 16000), "no timing without PCM");
		clock.reset();
		clock.append(500 * ns_per_ms, 0);
		clock.append(600 * ns_per_ms, 1600);
		a = clock.consume(1600, 16000);
		check(a && a->start == 500 * ns_per_ms, "resampler delayed output retains initial anchor");
		auto first = speech_span(100 * ns_per_ms, 0, 1600, 16000);
		auto next = speech_span(100 * ns_per_ms, 1600, 3200, 16000);
		check(first.start == 100 && first.end == 200 && next.start == 200 && next.end == 300,
		      "multiple final segments use independent starts");
		auto continued = speech_span(300 * ns_per_ms, 0, 1600, 16000, next.start);
		check(continued.start == 200 && continued.end == 400, "continued speech");
		check(!ordered_duration(100, 99) && ordered_duration(100, 100) == 0, "reversed and zero spans");
		check(partial_elapsed(300, 400, 0) == 100 && partial_elapsed(300, 400, 450) == 0 &&
		      partial_elapsed(300, 450, 400) == 50, "partial cadence");
		auto cue = output_cue(500, 100, 450);
		check(cue && cue->start == 0 && cue->end == 50, "clip to recording start");
		check(!output_cue(400, 100, 450) && !output_cue(500, 0, 450), "no invalid cues");
		std::cout << "ASR timing regression passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
