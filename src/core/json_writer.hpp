#pragma once

#include "core/types.hpp"

#include <filesystem>
#include <string>

namespace calltap {

// Escape a UTF-8 string into a valid JSON quoted string literal (RFC 8259).
std::string JsonEscapeString(std::string_view input);

// Serialize SessionMetadata into pretty-printed UTF-8 JSON for AI pipelines.
std::string SerializeSessionMetadataJson(const SessionMetadata& meta);

// Atomically write metadata JSON (writes *.json.tmp, flushes, then renames into place).
bool WriteSessionMetadataAtomic(const std::filesystem::path& json_path,
                                const SessionMetadata& meta,
                                std::string* error_out = nullptr);

} // namespace calltap
