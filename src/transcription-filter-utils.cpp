#include "transcription-filter-utils.h"

#include <obs-module.h>
#include <cstring>

namespace {

bool is_text_output(obs_source_t *source)
{
	if (!source)
		return false;
	const char *id = obs_source_get_id(source);
	return id && (std::strcmp(id, "text_gdiplus_v3") == 0 ||
		      std::strcmp(id, "text_gdiplus_v2") == 0 ||
		      std::strcmp(id, "text_ft2_source_v2") == 0);
}

} // namespace

bool add_sources_to_list(void *list_property, obs_source_t *source)
{
	if (!is_text_output(source))
		return true;
	obs_property_t *sources = static_cast<obs_property_t *>(list_property);
	const char *name = obs_source_get_name(source);
	obs_property_list_add_string(sources, name, name);
	return true;
}
