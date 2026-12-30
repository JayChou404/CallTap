#include "core/flac_encoder.hpp"

#include "core/hash.hpp"
#include "core/types.hpp"
#include "core/wav_rf64.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

namespace calltap {
namespace {

constexpr uint32_t kFlacBlockSize = 4096;

// Precomputed CRC-8 (poly 0x07) and CRC-16 (poly 0x8005) tables per RFC 9639.
struct CrcTables {
    std::array<uint8_t, 256> crc8{};
    std::array<uint16_t, 256> crc16{};

    CrcTables() {
        for (int i = 0; i < 256; ++i) {
            uint8_t c8 = static_cast<uint8_t>(i);
            for (int b = 0; b < 8; ++b) {
                c8 = (c8 & 0x80u) ? static_cast<uint8_t>((c8 << 1) ^ 0x07u) : static_cast<uint8_t>(c8 << 1);
            }
            crc8[static_cast<size_t>(i)] = c8;

            uint16_t c16 = static_cast<uint16_t>(i << 8);
            for (int b = 0; b < 8; ++b) {
                c16 = (c16 & 0x8000u) ? static_cast<uint16_t>((c16 << 1) ^ 0x8005u)
                                      : static_cast<uint16_t>(c16 << 1);
            }
            crc16[static_cast<size_t>(i)] = c16;
        }
    }
};

const CrcTables& GetCrcTables() {
    static const CrcTables tables;
    return tables;
}

uint8_t ComputeCrc8(const uint8_t* data, size_t len) noexcept {
    const auto& tbl = GetCrcTables().crc8;
    uint8_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc = tbl[crc ^ data[i]];
    }
    return crc;
}

uint16_t ComputeCrc16(const uint8_t* data, size_t len) noexcept {
    const auto& tbl = GetCrcTables().crc16;
    uint16_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc = static_cast<uint16_t>((crc << 8) ^ tbl[((crc >> 8) ^ data[i]) & 0xFFu]);
    }
    return crc;
}

class BitWriter {
public:
    void Clear() {
        bytes_.clear();
        accum_ = 0;
        bits_in_accum_ = 0;
    }

    void Reserve(size_t n) { bytes_.reserve(n); }

    void WriteBits(uint64_t val, int count) {
        if (count <= 0) {
            return;
        }
        const uint64_t mask = (count >= 64) ? ~uint64_t{0} : ((uint64_t{1} << count) - 1ULL);
        val &= mask;

        if (bits_in_accum_ + count <= 64) {
            accum_ = (accum_ << count) | val;
            bits_in_accum_ += count;
            FlushFullBytes();
        } else {
            const int first = 64 - bits_in_accum_;
            const int rem = count - first;
            accum_ = (accum_ << first) | (val >> rem);
            bits_in_accum_ = 64;
            FlushFullBytes();
            accum_ = val & ((uint64_t{1} << rem) - 1ULL);
            bits_in_accum_ = rem;
            FlushFullBytes();
        }
    }

    void WriteSigned(int32_t val, int bits) {
        WriteBits(static_cast<uint32_t>(val), bits);
    }

    void WriteUnary(uint32_t zeros) {
        while (zeros >= 32) {
            WriteBits(0, 32);
            zeros -= 32;
        }
        if (zeros > 0) {
            WriteBits(0, static_cast<int>(zeros));
        }
        WriteBits(1, 1);
    }

    void AlignToByte() {
        if (bits_in_accum_ > 0) {
            const int pad = 8 - bits_in_accum_;
            bytes_.push_back(static_cast<uint8_t>((accum_ << pad) & 0xFFu));
            accum_ = 0;
            bits_in_accum_ = 0;
        }
    }

    void WriteByteAligned(uint8_t b) {
        bytes_.push_back(b);
    }

    const std::vector<uint8_t>& Data() const noexcept { return bytes_; }

private:
    void FlushFullBytes() {
        while (bits_in_accum_ >= 8) {
            bits_in_accum_ -= 8;
            bytes_.push_back(static_cast<uint8_t>((accum_ >> bits_in_accum_) & 0xFFu));
        }
        if (bits_in_accum_ == 0) {
            accum_ = 0;
        } else {
            accum_ &= ((uint64_t{1} << bits_in_accum_) - 1ULL);
        }
    }

    std::vector<uint8_t> bytes_;
    uint64_t accum_ = 0;
    int bits_in_accum_ = 0;
};

void WriteUtf8CodedNumber(BitWriter& bw, uint32_t v) {
    if (v <= 0x7Fu) {
        bw.WriteBits(v, 8);
    } else if (v <= 0x7FFu) {
        bw.WriteBits(0xC0u | (v >> 6), 8);
        bw.WriteBits(0x80u | (v & 0x3Fu), 8);
    } else if (v <= 0xFFFFu) {
        bw.WriteBits(0xE0u | (v >> 12), 8);
        bw.WriteBits(0x80u | ((v >> 6) & 0x3Fu), 8);
        bw.WriteBits(0x80u | (v & 0x3Fu), 8);
    } else if (v <= 0x1FFFFFu) {
        bw.WriteBits(0xF0u | (v >> 18), 8);
        bw.WriteBits(0x80u | ((v >> 12) & 0x3Fu), 8);
        bw.WriteBits(0x80u | ((v >> 6) & 0x3Fu), 8);
        bw.WriteBits(0x80u | (v & 0x3Fu), 8);
    } else if (v <= 0x3FFFFFFu) {
        bw.WriteBits(0xF8u | (v >> 24), 8);
        bw.WriteBits(0x80u | ((v >> 18) & 0x3Fu), 8);
        bw.WriteBits(0x80u | ((v >> 12) & 0x3Fu), 8);
        bw.WriteBits(0x80u | ((v >> 6) & 0x3Fu), 8);
        bw.WriteBits(0x80u | (v & 0x3Fu), 8);
    } else {
        bw.WriteBits(0xFCu | (v >> 30), 8);
        bw.WriteBits(0x80u | ((v >> 24) & 0x3Fu), 8);
        bw.WriteBits(0x80u | ((v >> 18) & 0x3Fu), 8);
        bw.WriteBits(0x80u | ((v >> 12) & 0x3Fu), 8);
        bw.WriteBits(0x80u | ((v >> 6) & 0x3Fu), 8);
        bw.WriteBits(0x80u | (v & 0x3Fu), 8);
    }
}

uint32_t SampleRateCode(uint32_t sr) noexcept {
    switch (sr) {
        case 88200:  return 1;
        case 176400: return 2;
        case 192000: return 3;
        case 8000:   return 4;
        case 16000:  return 5;
        case 22050:  return 6;
        case 24000:  return 7;
        case 32000:  return 8;
        case 44100:  return 9;
        case 48000:  return 10;
        case 96000:  return 11;
        default:     return 0; // Get from STREAMINFO
    }
}

inline uint32_t ZigZag(int32_t r) noexcept {
    return (r >= 0) ? (static_cast<uint32_t>(r) << 1)
                    : ((static_cast<uint32_t>(-(r + 1)) << 1) + 1u);
}

enum class SubframeKind : uint8_t {
    Constant = 0,
    Verbatim = 1,
    Fixed = 2,
};

struct SubframePlan {
    SubframeKind kind = SubframeKind::Verbatim;
    int order = 0;            // 0..4 for Fixed
    int partition_order = 0;  // 0..6
    int rice_coding_method = 0; // 0 = 4-bit Rice (0..14), 1 = 5-bit Rice (0..30)
    uint64_t total_bits = std::numeric_limits<uint64_t>::max();
    std::array<uint8_t, 64> rice_params{}; // Up to 2^6 = 64 partitions
};

void ComputeFixedResiduals(const int32_t* samples, uint32_t n, int order, std::vector<int32_t>& res) {
    res.resize(n - static_cast<uint32_t>(order));
    switch (order) {
        case 0:
            for (uint32_t i = 0; i < n; ++i) {
                res[i] = samples[i];
            }
            break;
        case 1:
            for (uint32_t i = 1; i < n; ++i) {
                res[i - 1] = samples[i] - samples[i - 1];
            }
            break;
        case 2:
            for (uint32_t i = 2; i < n; ++i) {
                res[i - 2] = samples[i] - 2 * samples[i - 1] + samples[i - 2];
            }
            break;
        case 3:
            for (uint32_t i = 3; i < n; ++i) {
                res[i - 3] = samples[i] - 3 * samples[i - 1] + 3 * samples[i - 2] - samples[i - 3];
            }
            break;
        case 4:
            for (uint32_t i = 4; i < n; ++i) {
                res[i - 4] = samples[i] - 4 * samples[i - 1] + 6 * samples[i - 2]
                             - 4 * samples[i - 3] + samples[i - 4];
            }
            break;
        default:
            break;
    }
}

uint64_t ChooseBestRiceParam(const uint32_t* folded, size_t count, int max_k, uint8_t& best_k) {
    // Fast initial estimate from mean folded magnitude
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i) {
        sum += folded[i];
    }

    int approx_k = 0;
    if (count > 0 && sum > 0) {
        uint64_t mean = sum / count;
        while (approx_k < max_k && (mean >> approx_k) > 1) {
            ++approx_k;
        }
    }

    // Search a tight neighborhood around approx_k (plus extremes) for exact minimum bits
    const int k_lo = std::max(0, approx_k - 2);
    const int k_hi = std::min(max_k, approx_k + 2);

    uint64_t best_bits = std::numeric_limits<uint64_t>::max();
    best_k = static_cast<uint8_t>(k_lo);

    for (int k = k_lo; k <= k_hi; ++k) {
        uint64_t bits = static_cast<uint64_t>(count) * static_cast<uint64_t>(k + 1);
        for (size_t i = 0; i < count; ++i) {
            bits += (folded[i] >> k);
        }
        if (bits < best_bits) {
            best_bits = bits;
            best_k = static_cast<uint8_t>(k);
        }
    }
    return best_bits;
}

SubframePlan PlanSubframe(const int32_t* samples,
                          uint32_t blocksize,
                          int subframe_bps,
                          int max_partition_order,
                          std::vector<int32_t>& scratch_res,
                          std::vector<uint32_t>& scratch_folded) {
    SubframePlan best;

    // 1. Check CONSTANT subframe (ideal for silent mic or silent loopback channel!)
    bool is_constant = true;
    const int32_t first = samples[0];
    for (uint32_t i = 1; i < blocksize; ++i) {
        if (samples[i] != first) {
            is_constant = false;
            break;
        }
    }
    if (is_constant) {
        best.kind = SubframeKind::Constant;
        best.total_bits = 8ULL + static_cast<uint64_t>(subframe_bps);
        return best;
    }

    // 2. Baseline VERBATIM subframe
    best.kind = SubframeKind::Verbatim;
    best.total_bits = 8ULL + static_cast<uint64_t>(blocksize) * static_cast<uint64_t>(subframe_bps);

    // 3. Evaluate FIXED predictor orders 0..4
    const int max_order = std::min(4, static_cast<int>(blocksize) - 1);
    for (int order = 0; order <= max_order; ++order) {
        ComputeFixedResiduals(samples, blocksize, order, scratch_res);
        const size_t res_count = scratch_res.size();
        scratch_folded.resize(res_count);
        for (size_t i = 0; i < res_count; ++i) {
            scratch_folded[i] = ZigZag(scratch_res[i]);
        }

        // Test valid partition orders (0 .. max_partition_order)
        for (int po = 0; po <= max_partition_order; ++po) {
            const uint32_t num_parts = 1u << po;
            if ((blocksize & (num_parts - 1u)) != 0) {
                break; // Higher partition orders won't divide blocksize either
            }
            const uint32_t part_size = blocksize >> po;
            if (part_size <= static_cast<uint32_t>(order)) {
                break;
            }

            // Compute optimal Rice params up to 30 first, then decide 4-bit vs 5-bit coding method
            std::array<uint8_t, 64> params{};
            bool needs_5bit = false;
            uint64_t residual_payload_bits = 0;
            size_t offset = 0;

            for (uint32_t p = 0; p < num_parts; ++p) {
                const size_t n_in_part = part_size - (p == 0 ? static_cast<size_t>(order) : 0);
                uint8_t k = 0;
                const uint64_t part_bits = ChooseBestRiceParam(scratch_folded.data() + offset, n_in_part, 30, k);
                params[p] = k;
                if (k >= 15) {
                    needs_5bit = true;
                }
                residual_payload_bits += part_bits;
                offset += n_in_part;
            }

            const int method = needs_5bit ? 1 : 0;
            const uint64_t param_hdr_bits = static_cast<uint64_t>(num_parts) * (method == 0 ? 4ULL : 5ULL);
            // Subframe header (8) + warmup (order * bps) + residual hdr (2 + 4) + params + residuals
            const uint64_t total_bits = 8ULL +
                                        static_cast<uint64_t>(order) * static_cast<uint64_t>(subframe_bps) +
                                        6ULL + param_hdr_bits + residual_payload_bits;

            if (total_bits < best.total_bits) {
                best.kind = SubframeKind::Fixed;
                best.order = order;
                best.partition_order = po;
                best.rice_coding_method = method;
                best.total_bits = total_bits;
                best.rice_params = params;
            }
        }
    }

    return best;
}

void EmitSubframe(BitWriter& bw,
                  const int32_t* samples,
                  uint32_t blocksize,
                  int subframe_bps,
                  const SubframePlan& plan,
                  std::vector<int32_t>& scratch_res) {
    // Subframe header: [0 pad (1)] [type (6)] [wasted_bits_flag=0 (1)]
    if (plan.kind == SubframeKind::Constant) {
        bw.WriteBits(0, 8);
        bw.WriteSigned(samples[0], subframe_bps);
        return;
    }

    if (plan.kind == SubframeKind::Verbatim) {
        bw.WriteBits(0x02u, 8); // (0 << 7) | (1 << 1) | 0
        for (uint32_t i = 0; i < blocksize; ++i) {
            bw.WriteSigned(samples[i], subframe_bps);
        }
        return;
    }

    // FIXED predictor: type = 8 + order -> header byte = ((8 + order) << 1)
    const uint8_t sub_hdr = static_cast<uint8_t>((8 + plan.order) << 1);
    bw.WriteBits(sub_hdr, 8);

    // Warm-up samples
    for (int i = 0; i < plan.order; ++i) {
        bw.WriteSigned(samples[i], subframe_bps);
    }

    // Residual coding header: [method (2)] [partition_order (4)]
    bw.WriteBits(static_cast<uint64_t>(plan.rice_coding_method), 2);
    bw.WriteBits(static_cast<uint64_t>(plan.partition_order), 4);

    ComputeFixedResiduals(samples, blocksize, plan.order, scratch_res);

    const uint32_t num_parts = 1u << plan.partition_order;
    const uint32_t part_size = blocksize >> plan.partition_order;
    const int param_bits = (plan.rice_coding_method == 0) ? 4 : 5;

    size_t offset = 0;
    for (uint32_t p = 0; p < num_parts; ++p) {
        const size_t n_in_part = part_size - (p == 0 ? static_cast<size_t>(plan.order) : 0);
        const uint8_t k = plan.rice_params[p];
        bw.WriteBits(k, param_bits);

        const uint32_t low_mask = (k == 0) ? 0u : ((1u << k) - 1u);
        for (size_t i = 0; i < n_in_part; ++i) {
            const uint32_t u = ZigZag(scratch_res[offset + i]);
            const uint32_t q = u >> k;
            bw.WriteUnary(q);
            if (k > 0) {
                bw.WriteBits(u & low_mask, k);
            }
        }
        offset += n_in_part;
    }
}

void WriteStreamInfoBlock(uint8_t out[38],
                          uint16_t min_blocksize,
                          uint16_t max_blocksize,
                          uint32_t min_framesize,
                          uint32_t max_framesize,
                          uint32_t sample_rate,
                          uint16_t channels,
                          uint16_t bits_per_sample,
                          uint64_t total_samples,
                          const std::array<uint8_t, 16>& md5) {
    // Metadata block header: last_block=1 (0x80), type=0 (STREAMINFO), length=34 (0x000022)
    out[0] = 0x80u;
    out[1] = 0x00u;
    out[2] = 0x00u;
    out[3] = 34u;

    uint8_t* p = out + 4;
    p[0] = static_cast<uint8_t>(min_blocksize >> 8);
    p[1] = static_cast<uint8_t>(min_blocksize & 0xFFu);
    p[2] = static_cast<uint8_t>(max_blocksize >> 8);
    p[3] = static_cast<uint8_t>(max_blocksize & 0xFFu);

    p[4] = static_cast<uint8_t>((min_framesize >> 16) & 0xFFu);
    p[5] = static_cast<uint8_t>((min_framesize >> 8) & 0xFFu);
    p[6] = static_cast<uint8_t>(min_framesize & 0xFFu);

    p[7] = static_cast<uint8_t>((max_framesize >> 16) & 0xFFu);
    p[8] = static_cast<uint8_t>((max_framesize >> 8) & 0xFFu);
    p[9] = static_cast<uint8_t>(max_framesize & 0xFFu);

    const uint64_t packed =
        (static_cast<uint64_t>(sample_rate & 0xFFFFFu) << 44) |
        (static_cast<uint64_t>((channels - 1u) & 0x7u) << 41) |
        (static_cast<uint64_t>((bits_per_sample - 1u) & 0x1Fu) << 36) |
        (total_samples & 0xFFFFFFFFFULL);

    for (int i = 0; i < 8; ++i) {
        p[10 + i] = static_cast<uint8_t>((packed >> (56 - i * 8)) & 0xFFu);
    }
    std::memcpy(p + 18, md5.data(), 16);
}

class FlacStreamEncoder {
public:
    bool Begin(const std::filesystem::path& flac_path,
               uint32_t sample_rate,
               uint16_t channels,
               int compression_level,
               std::string* error_out) {
        if (sample_rate == 0 || (channels != 1 && channels != 2)) {
            if (error_out) *error_out = "FLAC encoder supports 1 or 2 channels at non-zero sample rate";
            return false;
        }

        std::error_code ec;
        if (flac_path.has_parent_path()) {
            std::filesystem::create_directories(flac_path.parent_path(), ec);
        }

        out_.open(flac_path, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
        if (!out_.is_open()) {
            if (error_out) *error_out = "Failed to open output FLAC file: " + PathToUtf8(flac_path);
            return false;
        }

        sample_rate_ = sample_rate;
        channels_ = channels;
        max_partition_order_ = std::clamp(compression_level, 0, 6);
        total_frames_ = 0;
        frame_index_ = 0;
        min_frame_bytes_ = std::numeric_limits<uint32_t>::max();
        max_frame_bytes_ = 0;
        total_output_bytes_ = 0;

        // Write "fLaC" + placeholder STREAMINFO (38 bytes)
        out_.write("fLaC", 4);
        uint8_t placeholder[38]{};
        out_.write(reinterpret_cast<const char*>(placeholder), 38);
        total_output_bytes_ = 42;

        left_.resize(kFlacBlockSize);
        right_.resize(kFlacBlockSize);
        mid_.resize(kFlacBlockSize);
        side_.resize(kFlacBlockSize);
        bw_.Reserve(kFlacBlockSize * 6);
        return out_.good();
    }

    bool WriteInterleavedPcm16(const int16_t* samples, uint32_t frame_count, std::string* error_out) {
        if (frame_count == 0) {
            return true;
        }

        // Feed raw little-endian PCM bytes into STREAMINFO MD5
        const size_t raw_bytes = static_cast<size_t>(frame_count) * channels_ * sizeof(int16_t);
        md5_buf_.resize(raw_bytes);
        for (size_t i = 0; i < static_cast<size_t>(frame_count) * channels_; ++i) {
            const uint16_t u = static_cast<uint16_t>(samples[i]);
            md5_buf_[i * 2 + 0] = static_cast<uint8_t>(u & 0xFFu);
            md5_buf_[i * 2 + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
        }
        md5_.Update(md5_buf_.data(), raw_bytes);

        uint32_t pos = 0;
        while (pos < frame_count) {
            const uint32_t chunk = std::min(kFlacBlockSize, frame_count - pos);
            if (!EncodeBlock(samples + static_cast<size_t>(pos) * channels_, chunk, error_out)) {
                return false;
            }
            pos += chunk;
            total_frames_ += chunk;
        }
        return true;
    }

    bool Finish(FlacEncodeStats* stats_out, std::string* error_out) {
        if (!out_.is_open()) {
            return false;
        }
        const auto md5_digest = md5_.Finalize();
        const uint32_t min_fs = (min_frame_bytes_ == std::numeric_limits<uint32_t>::max()) ? 0 : min_frame_bytes_;

        uint8_t streaminfo[38];
        WriteStreamInfoBlock(streaminfo,
                             static_cast<uint16_t>(kFlacBlockSize),
                             static_cast<uint16_t>(kFlacBlockSize),
                             min_fs,
                             max_frame_bytes_,
                             sample_rate_,
                             channels_,
                             16,
                             total_frames_,
                             md5_digest);

        out_.seekp(4, std::ios::beg);
        out_.write(reinterpret_cast<const char*>(streaminfo), 38);
        out_.flush();
        const bool ok = out_.good();
        out_.close();

        if (!ok) {
            if (error_out) *error_out = "Failed finalizing FLAC STREAMINFO header";
            return false;
        }

        if (stats_out) {
            stats_out->total_frames = total_frames_;
            stats_out->input_pcm_bytes = total_frames_ * static_cast<uint64_t>(channels_) * sizeof(int16_t);
            stats_out->output_flac_bytes = total_output_bytes_;
            stats_out->compression_ratio =
                (stats_out->input_pcm_bytes > 0)
                    ? static_cast<double>(stats_out->output_flac_bytes) /
                          static_cast<double>(stats_out->input_pcm_bytes)
                    : 0.0;
        }
        return true;
    }

private:
    bool EncodeBlock(const int16_t* samples, uint32_t n, std::string* error_out) {
        bw_.Clear();

        // Separate channels and choose optimal stereo decorrelation
        uint32_t ch_assign = 0; // 0 = mono
        SubframePlan plan_ch0;
        SubframePlan plan_ch1;
        const int32_t* ptr_ch0 = left_.data();
        const int32_t* ptr_ch1 = right_.data();
        int bps_ch0 = 16;
        int bps_ch1 = 16;

        if (channels_ == 1) {
            for (uint32_t i = 0; i < n; ++i) {
                left_[i] = samples[i];
            }
            plan_ch0 = PlanSubframe(left_.data(), n, 16, max_partition_order_, scratch_res_, scratch_folded_);
            ch_assign = 0;
        } else {
            for (uint32_t i = 0; i < n; ++i) {
                const int32_t l = samples[i * 2 + 0];
                const int32_t r = samples[i * 2 + 1];
                left_[i] = l;
                right_[i] = r;
                // RFC 9639 §4.2: mid = floor((L + R) / 2), side = L - R
                mid_[i] = (l + r) >> 1;
                side_[i] = l - r;
            }

            const SubframePlan p_left =
                PlanSubframe(left_.data(), n, 16, max_partition_order_, scratch_res_, scratch_folded_);
            const SubframePlan p_right =
                PlanSubframe(right_.data(), n, 16, max_partition_order_, scratch_res_, scratch_folded_);
            const SubframePlan p_mid =
                PlanSubframe(mid_.data(), n, 16, max_partition_order_, scratch_res_, scratch_folded_);
            const SubframePlan p_side =
                PlanSubframe(side_.data(), n, 17, max_partition_order_, scratch_res_, scratch_folded_);

            // 1. Independent (L, R)
            uint64_t best_bits = p_left.total_bits + p_right.total_bits;
            ch_assign = 1; // 0001 = Left/Right independent
            plan_ch0 = p_left;
            plan_ch1 = p_right;
            ptr_ch0 = left_.data();
            ptr_ch1 = right_.data();
            bps_ch0 = 16;
            bps_ch1 = 16;

            // 2. Left-Side (L, S)
            if (p_left.total_bits + p_side.total_bits < best_bits) {
                best_bits = p_left.total_bits + p_side.total_bits;
                ch_assign = 8; // 1000 = Left/Side
                plan_ch0 = p_left;
                plan_ch1 = p_side;
                ptr_ch0 = left_.data();
                ptr_ch1 = side_.data();
                bps_ch0 = 16;
                bps_ch1 = 17;
            }

            // 3. Right-Side (S, R)
            if (p_side.total_bits + p_right.total_bits < best_bits) {
                best_bits = p_side.total_bits + p_right.total_bits;
                ch_assign = 9; // 1001 = Right/Side (Side first, Right second per RFC 9639!)
                plan_ch0 = p_side;
                plan_ch1 = p_right;
                ptr_ch0 = side_.data();
                ptr_ch1 = right_.data();
                bps_ch0 = 17;
                bps_ch1 = 16;
            }

            // 4. Mid-Side (M, S)
            if (p_mid.total_bits + p_side.total_bits < best_bits) {
                ch_assign = 10; // 1010 = Mid/Side
                plan_ch0 = p_mid;
                plan_ch1 = p_side;
                ptr_ch0 = mid_.data();
                ptr_ch1 = side_.data();
                bps_ch0 = 16;
                bps_ch1 = 17;
            }
        }

        // ---- Frame Header ----
        // Sync code (14 bits = 0x3FFE), reserved (1 = 0), blocking strategy (1 = 0 fixed)
        bw_.WriteBits(0xFFF8u, 16);

        uint32_t bs_code = 12; // 4096
        if (n != kFlacBlockSize) {
            bs_code = (n <= 256) ? 6u : 7u;
        }
        const uint32_t sr_code = SampleRateCode(sample_rate_);
        bw_.WriteBits((bs_code << 4) | sr_code, 8);

        // Channel assignment (4), sample size = 16-bit (3 bits = 0b100 = 4), reserved (1 = 0)
        bw_.WriteBits((ch_assign << 4) | (4u << 1) | 0u, 8);

        // Coded frame number (fixed-blocksize strategy)
        WriteUtf8CodedNumber(bw_, frame_index_++);

        // Uncommon block size tail
        if (bs_code == 6u) {
            bw_.WriteBits(n - 1u, 8);
        } else if (bs_code == 7u) {
            bw_.WriteBits(n - 1u, 16);
        }

        // Frame header CRC-8
        const uint8_t crc8 = ComputeCrc8(bw_.Data().data(), bw_.Data().size());
        bw_.WriteByteAligned(crc8);

        // ---- Subframes ----
        EmitSubframe(bw_, ptr_ch0, n, bps_ch0, plan_ch0, scratch_res_);
        if (channels_ == 2) {
            EmitSubframe(bw_, ptr_ch1, n, bps_ch1, plan_ch1, scratch_res_);
        }

        // ---- Frame Footer ----
        bw_.AlignToByte();
        const uint16_t crc16 = ComputeCrc16(bw_.Data().data(), bw_.Data().size());
        bw_.WriteByteAligned(static_cast<uint8_t>((crc16 >> 8) & 0xFFu));
        bw_.WriteByteAligned(static_cast<uint8_t>(crc16 & 0xFFu));

        const auto& frame_bytes = bw_.Data();
        const uint32_t fsize = static_cast<uint32_t>(frame_bytes.size());
        if (fsize < min_frame_bytes_) min_frame_bytes_ = fsize;
        if (fsize > max_frame_bytes_) max_frame_bytes_ = fsize;
        total_output_bytes_ += fsize;

        out_.write(reinterpret_cast<const char*>(frame_bytes.data()),
                   static_cast<std::streamsize>(frame_bytes.size()));
        if (!out_.good()) {
            if (error_out) *error_out = "I/O failure writing FLAC frame";
            return false;
        }
        return true;
    }

    std::fstream out_;
    uint32_t sample_rate_ = 48000;
    uint16_t channels_ = 2;
    int max_partition_order_ = 5;
    uint64_t total_frames_ = 0;
    uint32_t frame_index_ = 0;
    uint32_t min_frame_bytes_ = 0;
    uint32_t max_frame_bytes_ = 0;
    uint64_t total_output_bytes_ = 0;

    Md5 md5_;
    BitWriter bw_;
    std::vector<uint8_t> md5_buf_;
    std::vector<int32_t> left_;
    std::vector<int32_t> right_;
    std::vector<int32_t> mid_;
    std::vector<int32_t> side_;
    std::vector<int32_t> scratch_res_;
    std::vector<uint32_t> scratch_folded_;
};

} // namespace

bool EncodePcm16ToFlacFile(const int16_t* interleaved_samples,
                           uint64_t total_frames,
                           uint32_t sample_rate,
                           uint16_t channels,
                           const std::filesystem::path& flac_path,
                           int compression_level,
                           FlacEncodeStats* stats_out,
                           std::string* error_out) {
    FlacStreamEncoder enc;
    if (!enc.Begin(flac_path, sample_rate, channels, compression_level, error_out)) {
        return false;
    }

    uint64_t remaining = total_frames;
    const int16_t* ptr = interleaved_samples;
    while (remaining > 0) {
        const uint32_t batch = static_cast<uint32_t>(std::min<uint64_t>(remaining, kFlacBlockSize * 16ULL));
        if (!enc.WriteInterleavedPcm16(ptr, batch, error_out)) {
            return false;
        }
        ptr += static_cast<size_t>(batch) * channels;
        remaining -= batch;
    }
    return enc.Finish(stats_out, error_out);
}

bool EncodeWavFileToFlac(const std::filesystem::path& wav_path,
                         const std::filesystem::path& flac_path,
                         int compression_level,
                         FlacEncodeStats* stats_out,
                         std::string* error_out) {
    WavInfo info;
    if (!ReadWavInfo(wav_path, info, error_out)) {
        return false;
    }
    if (info.bits_per_sample != 16 || (info.channels != 1 && info.channels != 2)) {
        if (error_out) *error_out = "FLAC encoder expects 16-bit mono/stereo PCM WAV";
        return false;
    }

    std::ifstream in(wav_path, std::ios::binary);
    if (!in.is_open()) {
        if (error_out) *error_out = "Failed to open WAV input: " + PathToUtf8(wav_path);
        return false;
    }
    in.seekg(static_cast<std::streamoff>(info.data_offset), std::ios::beg);

    FlacStreamEncoder enc;
    if (!enc.Begin(flac_path, info.sample_rate, info.channels, compression_level, error_out)) {
        return false;
    }

    constexpr uint32_t kChunkFrames = kFlacBlockSize * 8;
    std::vector<int16_t> pcm_buf(static_cast<size_t>(kChunkFrames) * info.channels);

    uint64_t remaining = info.total_frames;
    while (remaining > 0) {
        const uint32_t to_read = static_cast<uint32_t>(std::min<uint64_t>(remaining, kChunkFrames));
        const size_t bytes = static_cast<size_t>(to_read) * info.channels * sizeof(int16_t);
        in.read(reinterpret_cast<char*>(pcm_buf.data()), static_cast<std::streamsize>(bytes));
        const size_t got_bytes = static_cast<size_t>(in.gcount());
        const uint32_t got_frames =
            static_cast<uint32_t>(got_bytes / (static_cast<size_t>(info.channels) * sizeof(int16_t)));
        if (got_frames == 0) {
            break;
        }
        if (!enc.WriteInterleavedPcm16(pcm_buf.data(), got_frames, error_out)) {
            return false;
        }
        remaining -= got_frames;
    }

    return enc.Finish(stats_out, error_out);
}

} // namespace calltap
