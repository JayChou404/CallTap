#pragma once

#include "core/types.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

namespace calltap {

class Logger {
public:
    static Logger& Instance();

    void Configure(const std::filesystem::path& log_file_path,
                   LogLevel min_level,
                   size_t max_bytes = 5 * 1024 * 1024);
    void SetLevel(LogLevel min_level);
    LogLevel Level() const noexcept;

    void Log(LogLevel level, std::string_view tag, std::string_view message);
    void Flush();

private:
    Logger() = default;
    void RotateIfNeededLocked();

    mutable std::mutex mutex_;
    std::filesystem::path log_path_;
    std::ofstream file_;
    size_t max_bytes_ = 5 * 1024 * 1024;
    size_t current_bytes_ = 0;
    std::atomic<LogLevel> min_level_{LogLevel::Info};
};

void LogDebug(std::string_view tag, std::string_view msg);
void LogInfo(std::string_view tag, std::string_view msg);
void LogWarn(std::string_view tag, std::string_view msg);
void LogError(std::string_view tag, std::string_view msg);

} // namespace calltap
