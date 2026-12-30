#include "core/archive_planner.hpp"
#include "core/types.hpp"

#include <array>
#include <cstdio>
#include <ctime>
#include <random>

namespace calltap {
namespace {

bool IsWindowsReservedName(std::string_view s) {
    const std::string low = ToLowerAscii(std::string(s));
    if (low == "con" || low == "prn" || low == "aux" || low == "nul") {
        return true;
    }
    if (low.size() == 4 && (low.starts_with("com") || low.starts_with("lpt")) &&
        low[3] >= '1' && low[3] <= '9') {
        return true;
    }
    return false;
}

std::string ReplaceAll(std::string text, std::string_view from, std::string_view to) {
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

} // namespace

std::string SanitizeFilenameComponent(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input) {
        if (c < 0x20u || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            out.push_back('_');
        } else if (c == ' ') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    // Strip trailing dots/spaces (invalid on Windows NTFS)
    while (!out.empty() && (out.back() == '.' || out.back() == ' ' || out.back() == '_')) {
        out.pop_back();
    }
    while (!out.empty() && (out.front() == '.' || out.front() == '_')) {
        out.erase(out.begin());
    }
    if (out.size() > 64) {
        out.resize(64);
    }
    if (out.empty() || IsWindowsReservedName(out)) {
        out = "CallApp";
    }
    return out;
}

std::string GenerateUuidV4() {
    thread_local std::mt19937_64 rng([] {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), rd(), rd()};
        return std::mt19937_64(seq);
    }());

    std::array<uint8_t, 16> bytes{};
    const uint64_t hi = rng();
    const uint64_t lo = rng();
    for (int i = 0; i < 8; ++i) {
        bytes[static_cast<size_t>(i)] = static_cast<uint8_t>((hi >> (i * 8)) & 0xFFu);
        bytes[static_cast<size_t>(i + 8)] = static_cast<uint8_t>((lo >> (i * 8)) & 0xFFu);
    }
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u); // Version 4
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u); // Variant RFC 4122

    char buf[40];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3],
                  bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11],
                  bytes[12], bytes[13], bytes[14], bytes[15]);
    return std::string(buf);
}

std::string FormatUtcIso8601(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    const auto epoch_ms = duration_cast<milliseconds>(tp.time_since_epoch()).count();
    const int64_t ms = ((epoch_ms % 1000) + 1000) % 1000;
    const std::time_t tt = static_cast<std::time_t>((epoch_ms - ms) / 1000);
    std::tm utc_tm{};
#ifdef _WIN32
    gmtime_s(&utc_tm, &tt);
#else
    gmtime_r(&tt, &utc_tm);
#endif
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec,
                  static_cast<int>(ms));
    return std::string(buf);
}

RecordingPaths PlanRecordingPaths(const std::filesystem::path& recordings_root,
                                  std::string_view app_display_name,
                                  std::chrono::system_clock::time_point local_start_time) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(local_start_time);
    std::tm local_tm{};
#ifdef _WIN32
    localtime_s(&local_tm, &tt);
#else
    localtime_r(&tt, &local_tm);
#endif

    char year_buf[32];
    char ym_buf[32];
    char stamp_buf[96];
    std::snprintf(year_buf, sizeof(year_buf), "%04d", local_tm.tm_year + 1900);
    std::snprintf(ym_buf, sizeof(ym_buf), "%04d-%02d", local_tm.tm_year + 1900, local_tm.tm_mon + 1);
    std::snprintf(stamp_buf, sizeof(stamp_buf), "%04d%02d%02d_%02d%02d%02d",
                  local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                  local_tm.tm_hour, local_tm.tm_min, local_tm.tm_sec);

    const std::filesystem::path dir = recordings_root / year_buf / ym_buf;
    const std::string clean_app = SanitizeFilenameComponent(app_display_name);
    const std::string base_stem = std::string(stamp_buf) + "_" + clean_app;

    std::error_code ec;
    RecordingPaths paths;
    paths.directory = dir;

    for (int suffix = 1; suffix < 10000; ++suffix) {
        const std::string candidate = (suffix == 1)
                                          ? base_stem
                                          : (base_stem + "_" + std::to_string(suffix));
        const auto rec = dir / Utf8ToPath(candidate + ".wav.recording");
        const auto wav = dir / Utf8ToPath(candidate + ".wav");
        const auto flac = dir / Utf8ToPath(candidate + ".flac");
        const auto json = dir / Utf8ToPath(candidate + ".json");

        if (!std::filesystem::exists(rec, ec) &&
            !std::filesystem::exists(wav, ec) &&
            !std::filesystem::exists(flac, ec) &&
            !std::filesystem::exists(json, ec)) {
            paths.stem = candidate;
            paths.wav_recording_path = rec;
            paths.wav_final_path = wav;
            paths.flac_final_path = flac;
            paths.json_path = json;
            return paths;
        }
    }

    // Fallback with UUID suffix if >10000 collisions in the exact same second
    const std::string fallback = base_stem + "_" + GenerateUuidV4().substr(0, 8);
    paths.stem = fallback;
    paths.wav_recording_path = dir / Utf8ToPath(fallback + ".wav.recording");
    paths.wav_final_path = dir / Utf8ToPath(fallback + ".wav");
    paths.flac_final_path = dir / Utf8ToPath(fallback + ".flac");
    paths.json_path = dir / Utf8ToPath(fallback + ".json");
    return paths;
}

std::string ExpandPostRecordCommand(std::string_view command_template,
                                    std::string_view audio_path,
                                    std::string_view json_path,
                                    std::string_view app_name,
                                    double duration_sec) {
    char dur_buf[32];
    std::snprintf(dur_buf, sizeof(dur_buf), "%.3f", duration_sec);
    std::string cmd(command_template);
    cmd = ReplaceAll(std::move(cmd), "{audio_path}", audio_path);
    cmd = ReplaceAll(std::move(cmd), "{json_path}", json_path);
    cmd = ReplaceAll(std::move(cmd), "{app_name}", app_name);
    cmd = ReplaceAll(std::move(cmd), "{duration_sec}", dur_buf);
    return cmd;
}

} // namespace calltap
