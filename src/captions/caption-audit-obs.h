#pragma once
#include "caption-audit-types.h"

namespace localvocal {
std::shared_ptr<CaptionAuditSink> acquire_caption_audit(unsigned retention_days) noexcept;
uint64_t next_caption_audit_filter_id() noexcept;
}
