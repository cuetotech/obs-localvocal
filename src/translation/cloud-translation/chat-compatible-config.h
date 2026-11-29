#pragma once
#include "chat-compatible-contract.h"
#include <obs-module.h>
#include <util/bmem.h>
#include <filesystem>
#include <fstream>

namespace localvocal {
struct ChatCatalog {
	std::vector<ChatProfile> profiles;
	std::string path, error;
};
inline ChatCatalog read_chat_catalog()
{
	ChatCatalog r;
	char *path = obs_module_config_path("compatible-models.json");
	if (!path) {
		r.error = "OBS could not locate LocalVocal configuration";
		return r;
	}
	r.path = path;
	bfree(path);
	try {
		const auto file = std::filesystem::u8path(r.path);
		if (!std::filesystem::exists(file)) {
			std::filesystem::create_directories(file.parent_path());
			std::ofstream out(file, std::ios::binary | std::ios::trunc);
			out << initial_chat_catalog_json();
			out.close();
			if (!out)
				throw TranslationError("Cannot create compatible-models.json");
		}
		if (std::filesystem::file_size(file) > 128 * 1024)
			throw TranslationError("Compatible model catalog exceeds 128 KiB");
		std::ifstream in(file, std::ios::binary);
		if (!in)
			throw TranslationError("Cannot read compatible-models.json");
		r.profiles = parse_chat_catalog(nlohmann::json::parse(in));
	} catch (const std::exception &) {
		r.error = "Cannot load compatible-models.json; check schema and endpoint/model IDs";
	}
	return r;
}
inline const ChatProfile *find_chat_profile(const ChatCatalog &catalog, const std::string &id)
{
	for (const auto &p : catalog.profiles)
		if (p.id == id)
			return &p;
	return nullptr;
}
inline const ChatModel *find_chat_model(const ChatProfile &profile, obs_data_t *settings)
{
	const auto field = chat_model_setting(profile);
	const std::string id = obs_data_has_user_value(settings, field.c_str()) ?
		obs_data_get_string(settings, field.c_str()) : profile.models.front().id;
	for (const auto &m : profile.models)
		if (m.id == id)
			return &m;
	return nullptr;
}
} // namespace localvocal
