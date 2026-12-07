#include "../../src/asr/transcribe-contract.h"
#include <iostream>
#include <limits>
#include <stdexcept>
using namespace localvocal::asr;
static void check(bool condition, const char *message)
{
	if (!condition)
		throw std::runtime_error(message);
}
int main()
{
	try {
		TranscribeConfig c{"ko", "sensevoice-q8", std::string(64, 'a'), 8767, 5000};
		check(c.valid(), "valid settings");
		c.language = "auto";
		check(!c.valid(), "explicit language only");
		c.language = "en";
		c.token = "bad";
		check(!c.valid(), "reject bad token");
		check(!valid_transcribe_id("bad\r\n"), "reject header injection");
		check(valid_transcribe_commit("60f6f85") && !valid_transcribe_commit("60f6"), "pin");
		check(!valid_transcribe_commit("abcdef1"), "wrong runtime");
		check(valid_transcribe_commit("af4ea6d", true) && !valid_transcribe_commit("af4ea6d") &&
		      !valid_transcribe_commit("60f6f85", true), "separate managed/manual release pins");
		const float pcm[] = {-2.0f, 0.0f, 2.0f, std::numeric_limits<float>::quiet_NaN()};
		const auto bytes = pcm16le(pcm, 4);
		check(bytes.size() == 8, "byte count");
		check(static_cast<unsigned char>(bytes[0]) == 1 &&
		      static_cast<unsigned char>(bytes[1]) == 128, "negative clamp LE");
		check(static_cast<unsigned char>(bytes[4]) == 255 &&
		      static_cast<unsigned char>(bytes[5]) == 127, "positive clamp LE");
		check(bytes[2] == 0 && bytes[3] == 0 && bytes[6] == 0 && bytes[7] == 0, "zero/NaN");
		check(pcm16le(pcm, transcribe_max_frames + 1).empty() && pcm16le(nullptr, 1).empty(), "bounded PCM");
		std::cout << "transcribe.cpp protocol contract checks passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
