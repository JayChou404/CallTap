#include "core/json_writer.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace calltap {
namespace {

std::string FormatDouble(double val, int decimals) {
    if (!std::isfinite(val)) {
        val = 0.0;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, val);
    return std::string(buf);
}

} // namespace

std::string JsonEscapeString(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    out.push_back('"');
    for (unsigned char c : input) {
        switch (c) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b");  break;
            case '\f': out.append("\\f");  break;
            case '\n': out.append("\\n");  break;
            case '\r': out.append("\\r");  break;
            case '\t': out.append("\\t");  break;
            default:
                if (c < 0x20u) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned int>(c));
                    out.append(hex);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::string SerializeSessionMetadataJson(const SessionMetadata& meta) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"schema_version\": " << meta.schema_version << ",\n";
    os << "  \"call_id\": " << JsonEscapeString(meta.call_id) << ",\n";

    os << "  \"app\": {\n";
    os << "    \"display_name\": " << JsonEscapeString(meta.display_name) << ",\n";
    os << "    \"exe\": " << JsonEscapeString(meta.exe) << ",\n";
    os << "    \"root_pid\": " << meta.root_pid << ",\n";
    os << "    \"matched_pids\": [";
    for (size_t i = 0; i < meta.matched_pids.size(); ++i) {
        if (i > 0) os << ", ";
        os << meta.matched_pids[i];
    }
    os << "],\n";
    os << "    \"window_title\": " << JsonEscapeString(meta.window_title) << ",\n";
    os << "    \"trigger_mode\": " << JsonEscapeString(meta.trigger_mode) << "\n";
    os << "  },\n";

    os << "  \"timing\": {\n";
    os << "    \"start_utc\": " << JsonEscapeString(meta.start_utc) << ",\n";
    os << "    \"end_utc\": " << JsonEscapeString(meta.end_utc) << ",\n";
    os << "    \"duration_sec\": " << FormatDouble(meta.duration_sec, 3) << "\n";
    os << "  },\n";

    os << "  \"audio\": {\n";
    os << "    \"file\": " << JsonEscapeString(meta.audio_filename) << ",\n";
    os << "    \"format\": " << JsonEscapeString(meta.audio_format) << ",\n";
    os << "    \"sample_rate\": " << meta.sample_rate << ",\n";
    os << "    \"bits_per_sample\": " << meta.bits_per_sample << ",\n";
    os << "    \"channels\": " << meta.channels << ",\n";
    os << "    \"channel_map\": {\n";
    os << "      \"left\": \"local_microphone\",\n";
    os << "      \"right\": \"remote_process_loopback\"\n";
    os << "    },\n";
    os << "    \"total_frames\": " << meta.total_frames << ",\n";
    os << "    \"sha256\": " << JsonEscapeString(meta.sha256) << "\n";
    os << "  },\n";

    os << "  \"capture_health\": {\n";
    os << "    \"mic_devices\": [";
    for (size_t i = 0; i < meta.health.mic_devices.size(); ++i) {
        if (i > 0) os << ", ";
        os << JsonEscapeString(meta.health.mic_devices[i]);
    }
    os << "],\n";
    os << "    \"mic_hot_swaps\": " << meta.health.mic_hot_swaps << ",\n";
    os << "    \"mic_drift_ppm_avg\": " << FormatDouble(meta.health.mic_drift_ppm_avg, 2) << ",\n";
    os << "    \"loopback_drift_ppm_avg\": " << FormatDouble(meta.health.loopback_drift_ppm_avg, 2) << ",\n";
    os << "    \"discontinuity_events\": " << meta.health.discontinuity_events << ",\n";
    os << "    \"dropped_frames\": " << meta.health.dropped_frames << ",\n";
    os << "    \"recovered_from_crash\": " << (meta.health.recovered_from_crash ? "true" : "false") << "\n";
    os << "  }\n";
    os << "}\n";
    return os.str();
}

bool WriteSessionMetadataAtomic(const std::filesystem::path& json_path,
                                const SessionMetadata& meta,
                                std::string* error_out) {
    std::error_code ec;
    if (json_path.has_parent_path()) {
        std::filesystem::create_directories(json_path.parent_path(), ec);
    }

    std::filesystem::path tmp_path = json_path;
    tmp_path += ".tmp";

    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            if (error_out) *error_out = "Failed to open temporary JSON file: " + PathToUtf8(tmp_path);
            return false;
        }
        const std::string payload = SerializeSessionMetadataJson(meta);
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.flush();
        if (!out.good()) {
            if (error_out) *error_out = "Failed while writing temporary JSON file";
            return false;
        }
    }

    std::filesystem::remove(json_path, ec);
    ec.clear();
    std::filesystem::rename(tmp_path, json_path, ec);
    if (ec) {
        if (error_out) *error_out = "Failed to atomically rename JSON metadata: " + ec.message();
        return false;
    }
    return true;
}

} // namespace calltap
