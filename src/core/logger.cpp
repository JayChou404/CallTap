#include "core/logger.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace calltap {
namespace {

const char* LevelTag(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DBG";
        case LogLevel::Info:  return "INF";
        case LogLevel::Warn:  return "WRN";
        case LogLevel::Error: return "ERR";
    }
    return "INF";
}

std::string CurrentLocalTimestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_val{};
#ifdef _WIN32
    localtime_s(&tm_val, &tt);
#else
    localtime_r(&tt, &tm_val);
#endif
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec,
                  static_cast<int>(ms.count()));
    return std::string(buf);
}

} // namespace

Logger& Logger::Instance() {
    static Logger instance;
    return instance;
}

void Logger::Configure(const std::filesystem::path& log_file_path,
                       LogLevel min_level,
                       size_t max_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    min_level_.store(min_level, std::memory_order_relaxed);
    max_bytes_ = max_bytes > 0 ? max_bytes : 5 * 1024 * 1024;
    log_path_ = log_file_path;

    if (file_.is_open()) {
        file_.close();
    }
    if (!log_path_.empty()) {
        std::error_code ec;
        if (log_path_.has_parent_path()) {
            std::filesystem::create_directories(log_path_.parent_path(), ec);
        }
        current_bytes_ = std::filesystem::exists(log_path_, ec)
                             ? static_cast<size_t>(std::filesystem::file_size(log_path_, ec))
                             : 0;
        file_.open(log_path_, std::ios::out | std::ios::app | std::ios::binary);
    }
}

void Logger::SetLevel(LogLevel min_level) {
    min_level_.store(min_level, std::memory_order_relaxed);
}

LogLevel Logger::Level() const noexcept {
    return min_level_.load(std::memory_order_relaxed);
}

void Logger::RotateIfNeededLocked() {
    if (log_path_.empty() || current_bytes_ < max_bytes_) {
        return;
    }
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
    std::error_code ec;
    auto rotated = log_path_;
    rotated += ".1";
    std::filesystem::remove(rotated, ec);
    std::filesystem::rename(log_path_, rotated, ec);
    current_bytes_ = 0;
    file_.open(log_path_, std::ios::out | std::ios::trunc | std::ios::binary);
}

void Logger::Log(LogLevel level, std::string_view tag, std::string_view message) {
    if (static_cast<uint8_t>(level) < static_cast<uint8_t>(min_level_.load(std::memory_order_relaxed))) {
        return;
    }

    std::string line;
    line.reserve(64 + tag.size() + message.size());
    line.append(CurrentLocalTimestamp());
    line.append(" [");
    line.append(LevelTag(level));
    line.append("] [");
    line.append(tag);
    line.append("] ");
    line.append(message);
    line.push_back('\n');

    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        RotateIfNeededLocked();
        file_.write(line.data(), static_cast<std::streamsize>(line.size()));
        current_bytes_ += line.size();
        if (level >= LogLevel::Warn) {
            file_.flush();
        }
    }
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
    if (wlen > 0) {
        std::wstring wline(static_cast<size_t>(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), wline.data(), wlen);
        OutputDebugStringW(wline.c_str());
    }
#endif
}

void Logger::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        file_.flush();
    }
}

void LogDebug(std::string_view tag, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Debug, tag, msg);
}

void LogInfo(std::string_view tag, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Info, tag, msg);
}

void LogWarn(std::string_view tag, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Warn, tag, msg);
}

void LogError(std::string_view tag, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Error, tag, msg);
}

} // namespace calltap
