#ifndef SUBTITLE_OVERLAY_POLICY_H
#define SUBTITLE_OVERLAY_POLICY_H

#include <cstring>

namespace localvocal {

constexpr const char *kSubtitleOverlayScene = "Subtitles Overlay";
// Caption sources and overlay scene items are provisioned by the operator.

inline bool source_choice_unset(const char *name)
{
	return !name || !*name || std::strcmp(name, "none") == 0 ||
	       std::strcmp(name, "(null)") == 0;
}

// A missing cloud destination must never inherit the General transcript destination.
inline const char *cloud_destination_or_none(const char *cloud_output)
{
	return source_choice_unset(cloud_output) ? "" : cloud_output;
}

inline bool same_configured_text_source(const char *first, const char *second)
{
	return !source_choice_unset(first) && !source_choice_unset(second) &&
	       std::strcmp(first, second) == 0;
}

} // namespace localvocal

#endif // SUBTITLE_OVERLAY_POLICY_H
