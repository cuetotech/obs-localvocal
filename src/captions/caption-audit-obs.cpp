#include "caption-audit-obs.h"
#include "caption-audit-jsonl.h"
#include <obs-module.h>
#include <util/bmem.h>
#include "plugin-support.h"

namespace {
std::mutex session_mutex;
std::shared_ptr<localvocal::CaptionAuditWriter> session;
std::atomic<uint64_t> filter_id{0};
bool unloading = false;
}
namespace localvocal {
uint64_t next_caption_audit_filter_id() noexcept
{
	return ++filter_id;
}
std::shared_ptr<CaptionAuditSink> acquire_caption_audit(unsigned retention_days) noexcept
{
	try {
		std::lock_guard<std::mutex> lock(session_mutex);
		if (unloading)
			return {};
		if (!session) {
			char *path = obs_module_config_path("translation-audit");
			if (!path) {
				obs_log(LOG_WARNING, "LocalVocal cannot resolve translation audit directory");
				return {};
			}
			std::unique_ptr<char, decltype(&bfree)> owned(path, bfree);
			session = std::make_shared<CaptionAuditWriter>(std::filesystem::u8path(path),
				retention_days, [](const char *notice) { obs_log(LOG_INFO, "%s", notice); },
				LOCALVOCAL_BUILD_REVISION);
			obs_log(LOG_INFO, "LocalVocal translation audit directory: %s", path);
		} else if (session->retention_days() != retention_days) {
			obs_log(LOG_INFO, "LocalVocal audit retention already set to %u days for this session; restart to change",
				session->retention_days());
		}
		return session;
	} catch (...) {
		obs_log(LOG_WARNING, "LocalVocal could not initialize translation audit; translation continues");
		return {};
	}
}
}
extern "C" void localvocal_shutdown_caption_audit(void)
{
	std::shared_ptr<localvocal::CaptionAuditWriter> active;
	{
		std::lock_guard<std::mutex> lock(session_mutex);
		unloading = true;
		active = std::move(session);
	}
	if (active)
		active->stop();
}
