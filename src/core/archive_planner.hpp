#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace calltap {

struct RecordingPaths {
    std::filesystem::path directory;          // recordings/YYYY/YYYY-MM
    std::string stem;                         // YYYYMMDD_HHMMSS_<AppName>[_2]
    std::filesystem::path wav_recording_path; // <dir>/<stem>.wav.recording
    std::filesystem::path wav_final_path;     // <dir>/<stem>.wav
    std::filesystem::path flac_final_path;    // <dir>/<stem>.flac
    std::filesystem::path json_path;          // <dir>/<stem>.json
};

// Sanitize an application label so it is safe on NTFS / Windows paths.
std::string SanitizeFilenameComponent(std::string_view input);

// Generate a random RFC 4122 UUID v4 string.
std::string GenerateUuidV4();

// Format a system_clock time point as UTC ISO-8601 (YYYY-MM-DDTHH:MM:SS.mmmZ).
std::string FormatUtcIso8601(std::chrono::system_clock::time_point tp);

// Plan unique archive paths under <recordings_root>/YYYY/YYYY-MM/YYYYMMDD_HHMMSS_<App>.
RecordingPaths PlanRecordingPaths(const std::filesystem::path& recordings_root,
                                  std::string_view app_display_name,
                                  std::chrono::system_clock::time_point local_start_time);

// Expand hook template placeholders: {audio_path}, {json_path}, {app_name}, {duration_sec}.
std::string ExpandPostRecordCommand(std::string_view command_template,
                                    std::string_view audio_path,
                                    std::string_view json_path,
                                    std::string_view app_name,
                                    double duration_sec);

} // namespace calltap
