#include "../../src/asr/nemo-contract.h"
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace localvocal::asr;
static void check(bool ok)
{
	if (!ok) { std::cerr << "NeMo contract assertion failed\n"; std::exit(1); }
}
int main()
{
	check(backend_from_setting("") == Backend::Whisper);
	check(backend_from_setting("nemo") == Backend::Nemo);
	check(locale("ko") == "ko-KR" && locale("en") == "en-US");
	check(locale("auto").empty() && locale("fr").empty());
	check(valid_chunk(80) && valid_chunk(160) && valid_chunk(320) && valid_chunk(560));
	check(!valid_chunk(1) && !valid_chunk(1000));
	check(pcm16(0) == 0 && pcm16(2) == 32767 && pcm16(-2) == -32767);
	check(pcm16(std::numeric_limits<float>::quiet_NaN()) == 0);
	check(final_end_ms(1.6, 1600, 800) == 1600);
	check(final_end_ms(1.6, 1600, 1600) == 0);
	check(final_end_ms(1.2, 1600, 1400) == 0);
	check(final_end_ms(1.68, 1600, 800) == 1600);
	check(final_end_ms(1.9, 1600, 800) == 0);
	check(final_end_ms(-1, 1600, 0) == 0);
	check(final_end_ms(std::numeric_limits<double>::infinity(), 1600, 0) == 0);
}
