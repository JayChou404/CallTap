#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace calltap {

struct FlacEncodeStats {
    uint64_t total_frames = 0;
    uint64_t input_pcm_bytes = 0;
    uint64_t output_flac_bytes = 0;
    double compression_ratio = 0.0;
};

// Pure C++20 RFC 9639 lossless FLAC encoder (zero third-party dependencies).
// Encodes 16-bit mono or stereo PCM (e.g. from StreamingRf64WavWriter) using:
// - Fixed-blocksize 4096-sample frames
// - Optimal stereo decorrelation (Independent / Left-Side / Right-Side / Mid-Side)
// - Optimal subframe selection (CONSTANT / FIXED orders 0..4 / VERBATIM)
// - Partitioned adaptive 4-bit / 5-bit Rice coding
// - Strict CRC-8 frame header, CRC-16 frame footer, and STREAMINFO raw PCM MD5 digest
bool EncodeWavFileToFlac(const std::filesystem::path& wav_path,
                         const std::filesystem::path& flac_path,
                         int compression_level = 5,
                         FlacEncodeStats* stats_out = nullptr,
                         std::string* error_out = nullptr);

// Directly encode an in-memory 16-bit interleaved PCM buffer to a FLAC file.
bool EncodePcm16ToFlacFile(const int16_t* interleaved_samples,
                           uint64_t total_frames,
                           uint32_t sample_rate,
                           uint16_t channels,
                           const std::filesystem::path& flac_path,
                           int compression_level = 5,
                           FlacEncodeStats* stats_out = nullptr,
                           std::string* error_out = nullptr);

} // namespace calltap
