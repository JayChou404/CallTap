#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace calltap {

struct WavInfo {
    uint32_t sample_rate = 48000;
    uint16_t channels = 2;
    uint16_t bits_per_sample = 16;
    uint64_t total_frames = 0;
    uint64_t data_offset = 0;
    uint64_t data_bytes = 0;
    bool is_rf64 = false;
};

// Crash-safe streaming WAV writer with automatic zero-copy in-place RIFF -> RF64 upgrade
// once the file exceeds `rf64_threshold_bytes` (default 0xFFFFFFFF bytes = 4 GiB - 1).
// Fixed 80-byte header with 28-byte JUNK placeholder reserved for ds64 promotion.
class StreamingRf64WavWriter {
public:
    static constexpr uint64_t kHeaderSize = 80;
    static constexpr uint64_t kDefaultRf64Threshold = 0xFFFFFFFFULL;

    StreamingRf64WavWriter() = default;
    ~StreamingRf64WavWriter();

    StreamingRf64WavWriter(const StreamingRf64WavWriter&) = delete;
    StreamingRf64WavWriter& operator=(const StreamingRf64WavWriter&) = delete;

    bool Open(const std::filesystem::path& path,
              uint32_t sample_rate,
              uint16_t channels = 2,
              uint16_t bits_per_sample = 16,
              uint64_t rf64_threshold_bytes = kDefaultRf64Threshold,
              std::string* error_out = nullptr);

    // Append interleaved signed 16-bit PCM frames (`frame_count * channels` samples).
    bool WriteFrames(const int16_t* interleaved_samples, size_t frame_count, std::string* error_out = nullptr);

    // Patch header sizes in-place and flush stream to disk (call periodically for crash resilience).
    bool FlushHeader(std::string* error_out = nullptr);

    // Finalize header and close file.
    bool Finalize(std::string* error_out = nullptr);

    bool IsOpen() const noexcept { return file_.is_open(); }
    bool IsRf64() const noexcept { return is_rf64_; }
    uint64_t TotalFrames() const noexcept { return total_frames_; }
    uint64_t DataBytes() const noexcept { return data_bytes_; }
    uint32_t SampleRate() const noexcept { return sample_rate_; }
    uint16_t Channels() const noexcept { return channels_; }

private:
    bool PatchHeaderInternal(std::string* error_out);

    std::filesystem::path path_;
    std::fstream file_;
    uint32_t sample_rate_ = 48000;
    uint16_t channels_ = 2;
    uint16_t bits_per_sample_ = 16;
    uint64_t rf64_threshold_ = kDefaultRf64Threshold;
    uint64_t total_frames_ = 0;
    uint64_t data_bytes_ = 0;
    bool is_rf64_ = false;
};

// Parse an existing RIFF WAV or RF64 WAV file header.
bool ReadWavInfo(const std::filesystem::path& path, WavInfo& out, std::string* error_out = nullptr);

// Repair an orphaned *.wav.recording left behind by a crash or sudden power loss:
// aligns trailing byte count to whole audio frames and patches RIFF/RF64 header sizes in-place.
bool RepairOrphanWavRecording(const std::filesystem::path& path,
                              WavInfo& repaired_info,
                              std::string* error_out = nullptr);

} // namespace calltap
