#include "core/wav_rf64.hpp"
#include "core/types.hpp"

#include <array>
#include <cstring>

namespace calltap {
namespace {

void PutU16LE(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void PutU32LE(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void PutU64LE(uint8_t* p, uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

uint16_t GetU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t GetU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t GetU64LE(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

void BuildHeaderBytes(std::array<uint8_t, 80>& hdr,
                      uint32_t sample_rate,
                      uint16_t channels,
                      uint16_t bits_per_sample,
                      uint64_t data_bytes,
                      uint64_t total_frames,
                      bool rf64) {
    hdr.fill(0);
    const uint64_t riff_size_64 = (80ULL - 8ULL) + data_bytes;
    const uint16_t block_align = static_cast<uint16_t>(channels * (bits_per_sample / 8));
    const uint32_t byte_rate = sample_rate * block_align;

    if (rf64) {
        std::memcpy(&hdr[0], "RF64", 4);
        PutU32LE(&hdr[4], 0xFFFFFFFFu);
        std::memcpy(&hdr[8], "WAVE", 4);
        std::memcpy(&hdr[12], "ds64", 4);
        PutU32LE(&hdr[16], 28u);
        PutU64LE(&hdr[20], riff_size_64);
        PutU64LE(&hdr[28], data_bytes);
        PutU64LE(&hdr[36], total_frames);
        PutU32LE(&hdr[44], 0u); // tableLength
    } else {
        std::memcpy(&hdr[0], "RIFF", 4);
        PutU32LE(&hdr[4], static_cast<uint32_t>(riff_size_64));
        std::memcpy(&hdr[8], "WAVE", 4);
        std::memcpy(&hdr[12], "JUNK", 4);
        PutU32LE(&hdr[16], 28u);
        // Bytes 20..47 remain zeroed placeholder for future in-place ds64 upgrade
    }

    std::memcpy(&hdr[48], "fmt ", 4);
    PutU32LE(&hdr[52], 16u);
    PutU16LE(&hdr[56], 1u); // WAVE_FORMAT_PCM
    PutU16LE(&hdr[58], channels);
    PutU32LE(&hdr[60], sample_rate);
    PutU32LE(&hdr[64], byte_rate);
    PutU16LE(&hdr[68], block_align);
    PutU16LE(&hdr[70], bits_per_sample);

    std::memcpy(&hdr[72], "data", 4);
    PutU32LE(&hdr[76], rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(data_bytes));
}

} // namespace

StreamingRf64WavWriter::~StreamingRf64WavWriter() {
    if (file_.is_open()) {
        Finalize(nullptr);
    }
}

bool StreamingRf64WavWriter::Open(const std::filesystem::path& path,
                                  uint32_t sample_rate,
                                  uint16_t channels,
                                  uint16_t bits_per_sample,
                                  uint64_t rf64_threshold_bytes,
                                  std::string* error_out) {
    if (file_.is_open()) {
        Finalize(nullptr);
    }
    if (sample_rate == 0 || channels == 0 || bits_per_sample != 16) {
        if (error_out) *error_out = "Unsupported WAV format parameters";
        return false;
    }

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    path_ = path;
    sample_rate_ = sample_rate;
    channels_ = channels;
    bits_per_sample_ = bits_per_sample;
    rf64_threshold_ = rf64_threshold_bytes;
    total_frames_ = 0;
    data_bytes_ = 0;
    is_rf64_ = false;

    file_.open(path_, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
    if (!file_.is_open()) {
        if (error_out) *error_out = "Failed to open WAV file for writing: " + PathToUtf8(path_);
        return false;
    }

    std::array<uint8_t, 80> hdr{};
    BuildHeaderBytes(hdr, sample_rate_, channels_, bits_per_sample_, 0, 0, false);
    file_.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    file_.flush();
    if (!file_.good()) {
        if (error_out) *error_out = "Failed to write initial WAV header";
        file_.close();
        return false;
    }
    return true;
}

bool StreamingRf64WavWriter::WriteFrames(const int16_t* interleaved_samples,
                                         size_t frame_count,
                                         std::string* error_out) {
    if (!file_.is_open()) {
        if (error_out) *error_out = "WAV writer is not open";
        return false;
    }
    if (frame_count == 0) {
        return true;
    }

    const size_t bytes = frame_count * static_cast<size_t>(channels_) * sizeof(int16_t);
    file_.write(reinterpret_cast<const char*>(interleaved_samples), static_cast<std::streamsize>(bytes));
    if (!file_.good()) {
        if (error_out) *error_out = "Failed writing PCM audio frames to disk";
        return false;
    }
    total_frames_ += frame_count;
    data_bytes_ += bytes;
    if (!is_rf64_ && (kHeaderSize + data_bytes_) > rf64_threshold_) {
        is_rf64_ = true;
    }
    return true;
}

bool StreamingRf64WavWriter::PatchHeaderInternal(std::string* error_out) {
    if (!file_.is_open()) {
        return false;
    }
    if ((kHeaderSize + data_bytes_) > rf64_threshold_) {
        is_rf64_ = true;
    }

    std::array<uint8_t, 80> hdr{};
    BuildHeaderBytes(hdr, sample_rate_, channels_, bits_per_sample_, data_bytes_, total_frames_, is_rf64_);

    file_.seekp(0, std::ios::beg);
    file_.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    file_.seekp(0, std::ios::end);
    file_.flush();
    if (!file_.good()) {
        if (error_out) *error_out = "Failed patching WAV/RF64 header";
        return false;
    }
    return true;
}

bool StreamingRf64WavWriter::FlushHeader(std::string* error_out) {
    return PatchHeaderInternal(error_out);
}

bool StreamingRf64WavWriter::Finalize(std::string* error_out) {
    if (!file_.is_open()) {
        return true;
    }
    const bool ok = PatchHeaderInternal(error_out);
    file_.close();
    return ok;
}

bool ReadWavInfo(const std::filesystem::path& path, WavInfo& out, std::string* error_out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        if (error_out) *error_out = "Cannot open WAV file: " + PathToUtf8(path);
        return false;
    }

    uint8_t top[12];
    in.read(reinterpret_cast<char*>(top), 12);
    if (in.gcount() != 12) {
        if (error_out) *error_out = "File too small to be a WAV file";
        return false;
    }

    const bool is_riff = (std::memcmp(top, "RIFF", 4) == 0);
    const bool is_rf64 = (std::memcmp(top, "RF64", 4) == 0);
    if ((!is_riff && !is_rf64) || std::memcmp(top + 8, "WAVE", 4) != 0) {
        if (error_out) *error_out = "Invalid RIFF/RF64 WAVE signature";
        return false;
    }

    out = WavInfo{};
    out.is_rf64 = is_rf64;

    bool have_fmt = false;
    bool have_data = false;
    uint64_t ds64_data_size = 0;
    uint64_t ds64_sample_count = 0;

    while (in.good()) {
        uint8_t chunk_hdr[8];
        in.read(reinterpret_cast<char*>(chunk_hdr), 8);
        if (in.gcount() != 8) {
            break;
        }
        const uint32_t chunk_size = GetU32LE(chunk_hdr + 4);
        const std::streampos payload_pos = in.tellg();

        if (std::memcmp(chunk_hdr, "ds64", 4) == 0 && chunk_size >= 28) {
            uint8_t ds[28];
            in.read(reinterpret_cast<char*>(ds), 28);
            if (in.gcount() == 28) {
                ds64_data_size = GetU64LE(ds + 8);
                ds64_sample_count = GetU64LE(ds + 16);
            }
        } else if (std::memcmp(chunk_hdr, "fmt ", 4) == 0 && chunk_size >= 16) {
            uint8_t fmt[16];
            in.read(reinterpret_cast<char*>(fmt), 16);
            if (in.gcount() == 16) {
                const uint16_t format_tag = GetU16LE(fmt + 0);
                if (format_tag != 1u && format_tag != 0xFFFEu) {
                    if (error_out) *error_out = "Unsupported non-PCM WAV format tag";
                    return false;
                }
                out.channels = GetU16LE(fmt + 2);
                out.sample_rate = GetU32LE(fmt + 4);
                out.bits_per_sample = GetU16LE(fmt + 14);
                have_fmt = true;
            }
        } else if (std::memcmp(chunk_hdr, "data", 4) == 0) {
            out.data_offset = static_cast<uint64_t>(payload_pos);
            out.data_bytes = (is_rf64 && chunk_size == 0xFFFFFFFFu)
                                 ? ds64_data_size
                                 : static_cast<uint64_t>(chunk_size);
            have_data = true;
            break;
        }

        // Advance to next chunk (RIFF chunks are 2-byte aligned)
        const uint64_t advance = static_cast<uint64_t>(chunk_size) + (chunk_size & 1u);
        in.seekg(payload_pos + static_cast<std::streamoff>(advance));
    }

    if (!have_fmt || !have_data || out.channels == 0 || out.bits_per_sample == 0) {
        if (error_out) *error_out = "Incomplete WAV header (missing fmt or data chunk)";
        return false;
    }

    const uint64_t frame_bytes = static_cast<uint64_t>(out.channels) * (out.bits_per_sample / 8);
    if (is_rf64 && ds64_sample_count > 0) {
        out.total_frames = ds64_sample_count;
    } else if (frame_bytes > 0) {
        out.total_frames = out.data_bytes / frame_bytes;
    }
    return true;
}

bool RepairOrphanWavRecording(const std::filesystem::path& path,
                              WavInfo& repaired_info,
                              std::string* error_out) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (error_out) *error_out = "Orphan WAV file not found";
        return false;
    }
    const uint64_t actual_size = std::filesystem::file_size(path, ec);
    if (ec || actual_size < StreamingRf64WavWriter::kHeaderSize) {
        if (error_out) *error_out = "Orphan WAV file smaller than 80-byte header";
        return false;
    }

    // Read our 80-byte CallTap WAV header to recover format parameters
    std::array<uint8_t, 80> hdr{};
    {
        std::ifstream in(path, std::ios::binary);
        in.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        if (in.gcount() != 80) {
            if (error_out) *error_out = "Failed reading 80-byte WAV header";
            return false;
        }
    }

    const bool valid_sig =
        (std::memcmp(&hdr[0], "RIFF", 4) == 0 || std::memcmp(&hdr[0], "RF64", 4) == 0) &&
        std::memcmp(&hdr[8], "WAVE", 4) == 0 &&
        std::memcmp(&hdr[48], "fmt ", 4) == 0 &&
        std::memcmp(&hdr[72], "data", 4) == 0;
    if (!valid_sig) {
        if (error_out) *error_out = "Header signature does not match CallTap WAV layout";
        return false;
    }

    const uint16_t channels = GetU16LE(&hdr[58]);
    const uint32_t sample_rate = GetU32LE(&hdr[60]);
    const uint16_t bits_per_sample = GetU16LE(&hdr[70]);
    if (channels == 0 || sample_rate == 0 || bits_per_sample != 16) {
        if (error_out) *error_out = "Corrupted WAV format fields in header";
        return false;
    }

    const uint64_t frame_bytes = static_cast<uint64_t>(channels) * (bits_per_sample / 8);
    const uint64_t raw_data_bytes = actual_size - StreamingRf64WavWriter::kHeaderSize;
    const uint64_t aligned_frames = raw_data_bytes / frame_bytes;
    const uint64_t aligned_data_bytes = aligned_frames * frame_bytes;
    const uint64_t aligned_file_size = StreamingRf64WavWriter::kHeaderSize + aligned_data_bytes;

    if (aligned_file_size < actual_size) {
        std::filesystem::resize_file(path, aligned_file_size, ec);
        if (ec) {
            if (error_out) *error_out = "Failed truncating partial trailing frame: " + ec.message();
            return false;
        }
    }

    const bool use_rf64 = aligned_file_size > StreamingRf64WavWriter::kDefaultRf64Threshold;
    BuildHeaderBytes(hdr, sample_rate, channels, bits_per_sample, aligned_data_bytes, aligned_frames, use_rf64);

    {
        std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
        if (!io.is_open()) {
            if (error_out) *error_out = "Failed opening orphan WAV for header repair";
            return false;
        }
        io.seekp(0, std::ios::beg);
        io.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        io.flush();
        if (!io.good()) {
            if (error_out) *error_out = "Failed writing repaired WAV header";
            return false;
        }
    }

    repaired_info.sample_rate = sample_rate;
    repaired_info.channels = channels;
    repaired_info.bits_per_sample = bits_per_sample;
    repaired_info.total_frames = aligned_frames;
    repaired_info.data_offset = StreamingRf64WavWriter::kHeaderSize;
    repaired_info.data_bytes = aligned_data_bytes;
    repaired_info.is_rf64 = use_rf64;
    return true;
}

} // namespace calltap
