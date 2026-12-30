#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace calltap {

// Zero-dependency streaming SHA-256 (FIPS 180-4) for audio integrity digests.
class Sha256 {
public:
    Sha256();
    void Update(const uint8_t* data, size_t len);
    std::array<uint8_t, 32> Finalize();
    static std::string ToHex(const std::array<uint8_t, 32>& digest);
    static std::string HashBytesHex(const uint8_t* data, size_t len);
    static std::optional<std::string> HashFileHex(const std::filesystem::path& path);

private:
    void Transform(const uint8_t block[64]);

    std::array<uint32_t, 8> state_{};
    std::array<uint8_t, 64> buffer_{};
    uint64_t total_bits_ = 0;
    size_t buffer_len_ = 0;
    bool finalized_ = false;
};

// Zero-dependency streaming MD5 (RFC 1321) required by RFC 9639 FLAC STREAMINFO PCM checksum.
class Md5 {
public:
    Md5();
    void Update(const uint8_t* data, size_t len);
    std::array<uint8_t, 16> Finalize();
    static std::string ToHex(const std::array<uint8_t, 16>& digest);
    static std::string HashBytesHex(const uint8_t* data, size_t len);

private:
    void Transform(const uint8_t block[64]);

    std::array<uint32_t, 4> state_{};
    std::array<uint8_t, 64> buffer_{};
    uint64_t total_bits_ = 0;
    size_t buffer_len_ = 0;
    bool finalized_ = false;
};

} // namespace calltap
