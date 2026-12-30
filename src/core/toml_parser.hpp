#pragma once

#include "core/types.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace calltap {

struct ConfigParseResult {
    bool ok = false;
    AppConfig config;
    std::string error;
};

// Parse CallTap.toml content from UTF-8 text (tolerates UTF-8 BOM and CRLF).
ConfigParseResult ParseAppConfigToml(std::string_view toml_text);

// Load CallTap.toml from disk.
ConfigParseResult LoadAppConfigFile(const std::filesystem::path& path);

// Returns a well-commented default CallTap.toml template ready for first-run creation.
std::string GenerateDefaultConfigToml();

// Writes the default config template if the file does not already exist.
bool WriteDefaultConfigIfMissing(const std::filesystem::path& path, std::string* error_out = nullptr);

} // namespace calltap
