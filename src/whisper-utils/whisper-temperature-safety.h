#pragma once

#include <algorithm>
#include <cmath>

namespace localvocal {
inline void sanitize_whisper_temperature(float &temperature, float &temperature_inc)
{
	// Whisper's fallback loop cannot terminate when a tiny positive increment
	// fails to advance the floating-point temperature.
	if (!std::isfinite(temperature))
		temperature = 0.0f;
	temperature = std::clamp(temperature, 0.0f, 1.0f);
	if (!std::isfinite(temperature_inc) || temperature_inc < 0.01f)
		temperature_inc = 0.0f;
}
}
