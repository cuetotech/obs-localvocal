/*
obs-localvocal
Copyright (C) 2023 Roy Shilkrot roy.shil@gmail.com

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include <obs-module.h>
#include <plugin-support.h>
#include "translation-hotkeys.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return obs_module_text("LocalVocalPlugin");
}

extern struct obs_source_info transcription_filter_info;
extern void load_packet_callback_functions();
extern void localvocal_shutdown_caption_audit(void);

bool obs_module_load(void)
{
	obs_register_source(&transcription_filter_info);
	load_packet_callback_functions();
	localvocal_register_translation_hotkeys();
	obs_log(LOG_INFO, "plugin loaded successfully (version %s, revision %s)",
		PLUGIN_VERSION, LOCALVOCAL_BUILD_REVISION);
	return true;
}

void obs_module_unload(void)
{
	localvocal_unregister_translation_hotkeys();
	localvocal_shutdown_caption_audit();
	obs_log(LOG_INFO, "plugin unloaded");
}
