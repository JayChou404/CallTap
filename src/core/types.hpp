#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace calltap {

constexpr uint32_t kDefaultSampleRate = 48000;
constexpr uint16_t kDefaultChannels = 2;
constexpr uint16_t kDefaultBitsPerSample = 16;
constexpr uint32_t kMaxBlockFrames = 2048;

enum class LogLevel : uint8_t {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

enum class TriggerMode : uint8_t {
    Capture = 0, // Target process tree activates eCapture session (default)
    Render = 1,  // Target process tree renders active audio beyond onset debounce
    Both = 2,    // Requires both eCapture and eRender sessions active
};

enum class MicProcessingMode : uint8_t {
    Raw = 0,            // AUDCLNT_STREAMOPTIONS_RAW (auto-fallback to Default if unsupported)
    Default = 1,        // Standard shared-mode WASAPI capture
    Communications = 2, // AudioCategory_Communications (+ Win11 system AEC if available)
};

enum class FlacEncoderMode : uint8_t {
    Builtin = 0,  // Zero-dependency RFC 9639 built-in lossless FLAC encoder
    External = 1, // Invoke external flac.exe CLI
    None = 2,     // Keep raw lossless WAV only
};

// Fixed-capacity lock-free audio packet transferred from real-time WASAPI capture threads
// to the per-session QPC timeline aligner & mixer thread.
struct AudioBlock {
    uint64_t qpc_100ns = 0;        // Monotonic timestamp in 100-nanosecond ticks
    uint32_t sample_rate = 48000;  // Source sample rate in Hz (may change mid-call on BT HFP!)
    uint32_t frame_count = 0;      // Valid mono float32 frames in `samples`
    uint32_t generation = 0;       // Incremented on device hot-swap to reset resampler cleanly
    bool silent = false;           // AUDCLNT_BUFFERFLAGS_SILENT
    bool discontinuity = false;    // AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY
    std::array<float, kMaxBlockFrames> samples{};
};

struct TargetRule {
    std::string exe;                           // Case-insensitive executable basename, e.g. "Zoom.exe"
    std::string display_name;                  // Clean label for filenames & tray UI
    TriggerMode trigger = TriggerMode::Capture;
    std::optional<double> min_duration_sec;    // Optional per-app override
    std::optional<double> grace_period_sec;    // Optional per-app override
    double render_onset_sec = 3.0;             // Debounce window when trigger == Render
    float render_rms_threshold = 0.002f;       // ~ -54 dBFS minimum activity for Render trigger
};

struct AppConfig {
    // [general]
    std::string recordings_dir = "recordings";
    LogLevel log_level = LogLevel::Info;
    bool auto_start = false;
    uint32_t low_disk_warn_gb = 5;
    double min_duration_sec = 3.0;
    double grace_period_sec = 10.0;

    // [audio]
    uint32_t sample_rate = kDefaultSampleRate;
    MicProcessingMode mic_processing = MicProcessingMode::Raw;
    std::string mic_device_id;
    bool follow_target_mic = true;

    // [output]
    FlacEncoderMode flac_encoder = FlacEncoderMode::Builtin;
    std::string external_flac_path = "flac.exe";
    int flac_compression_level = 5; // 0..8
    bool keep_wav = false;
    bool write_metadata_json = true;
    bool capture_window_title = true;

    // [hooks]
    std::string post_record_command;

    // [[targets]]
    std::vector<TargetRule> targets;
};

struct CaptureHealthStats {
    std::vector<std::string> mic_devices;
    uint32_t mic_hot_swaps = 0;
    double mic_drift_ppm_avg = 0.0;
    double loopback_drift_ppm_avg = 0.0;
    uint64_t discontinuity_events = 0;
    uint64_t dropped_frames = 0;
    bool recovered_from_crash = false;
};

struct SessionMetadata {
    int schema_version = 1;
    std::string call_id;
    std::string display_name;
    std::string exe;
    uint32_t root_pid = 0;
    std::vector<uint32_t> matched_pids;
    std::string window_title;
    std::string trigger_mode = "capture";

    std::string start_utc;
    std::string end_utc;
    double duration_sec = 0.0;

    std::string audio_filename;
    std::string audio_format = "flac";
    uint32_t sample_rate = kDefaultSampleRate;
    uint16_t bits_per_sample = kDefaultBitsPerSample;
    uint16_t channels = kDefaultChannels;
    uint64_t total_frames = 0;
    std::string sha256;

    CaptureHealthStats health;
};

inline std::filesystem::path Utf8ToPath(const std::string& utf8) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

inline std::string PathToUtf8(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

inline std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

inline const char* TriggerModeToString(TriggerMode mode) {
    switch (mode) {
        case TriggerMode::Capture: return "capture";
        case TriggerMode::Render: return "render";
        case TriggerMode::Both: return "both";
    }
    return "capture";
}

inline const char* MicProcessingModeToString(MicProcessingMode mode) {
    switch (mode) {
        case MicProcessingMode::Raw: return "raw";
        case MicProcessingMode::Default: return "default";
        case MicProcessingMode::Communications: return "communications";
    }
    return "raw";
}

inline const char* FlacEncoderModeToString(FlacEncoderMode mode) {
    switch (mode) {
        case FlacEncoderMode::Builtin: return "builtin";
        case FlacEncoderMode::External: return "external";
        case FlacEncoderMode::None: return "none";
    }
    return "builtin";
}

} // namespace calltap
