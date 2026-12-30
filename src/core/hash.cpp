#include "core/hash.hpp"

#include <cstring>
#include <fstream>
#include <vector>

namespace calltap {
namespace {

constexpr uint32_t RotR32(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

constexpr uint32_t RotL32(uint32_t x, uint32_t n) noexcept {
    return (x << n) | (x >> (32u - n));
}

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

constexpr std::array<uint32_t, 64> kMd5S = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
};

constexpr std::array<uint32_t, 64> kMd5K = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
};

std::string BytesToHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[2 * i] = kHex[data[i] >> 4];
        out[2 * i + 1] = kHex[data[i] & 0x0Fu];
    }
    return out;
}

} // namespace

// ======================== SHA-256 ========================

Sha256::Sha256() {
    state_ = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
}

void Sha256::Transform(const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = RotR32(w[i - 15], 7) ^ RotR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = RotR32(w[i - 2], 17) ^ RotR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];
    uint32_t e = state_[4];
    uint32_t f = state_[5];
    uint32_t g = state_[6];
    uint32_t h = state_[7];

    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = RotR32(e, 6) ^ RotR32(e, 11) ^ RotR32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + S1 + ch + kSha256K[static_cast<size_t>(i)] + w[i];
        const uint32_t S0 = RotR32(a, 2) ^ RotR32(a, 13) ^ RotR32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::Update(const uint8_t* data, size_t len) {
    if (finalized_ || len == 0) {
        return;
    }
    total_bits_ += static_cast<uint64_t>(len) * 8ULL;

    size_t offset = 0;
    if (buffer_len_ > 0) {
        const size_t need = 64 - buffer_len_;
        const size_t take = len < need ? len : need;
        std::memcpy(buffer_.data() + buffer_len_, data, take);
        buffer_len_ += take;
        offset += take;
        if (buffer_len_ == 64) {
            Transform(buffer_.data());
            buffer_len_ = 0;
        }
    }
    while (offset + 64 <= len) {
        Transform(data + offset);
        offset += 64;
    }
    if (offset < len) {
        buffer_len_ = len - offset;
        std::memcpy(buffer_.data(), data + offset, buffer_len_);
    }
}

std::array<uint8_t, 32> Sha256::Finalize() {
    if (!finalized_) {
        buffer_[buffer_len_++] = 0x80u;
        if (buffer_len_ > 56) {
            std::memset(buffer_.data() + buffer_len_, 0, 64 - buffer_len_);
            Transform(buffer_.data());
            buffer_len_ = 0;
        }
        std::memset(buffer_.data() + buffer_len_, 0, 56 - buffer_len_);
        for (int i = 0; i < 8; ++i) {
            buffer_[static_cast<size_t>(56 + i)] =
                static_cast<uint8_t>((total_bits_ >> (56 - i * 8)) & 0xFFu);
        }
        Transform(buffer_.data());
        finalized_ = true;
    }

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[static_cast<size_t>(i * 4 + 0)] = static_cast<uint8_t>((state_[static_cast<size_t>(i)] >> 24) & 0xFFu);
        out[static_cast<size_t>(i * 4 + 1)] = static_cast<uint8_t>((state_[static_cast<size_t>(i)] >> 16) & 0xFFu);
        out[static_cast<size_t>(i * 4 + 2)] = static_cast<uint8_t>((state_[static_cast<size_t>(i)] >> 8) & 0xFFu);
        out[static_cast<size_t>(i * 4 + 3)] = static_cast<uint8_t>(state_[static_cast<size_t>(i)] & 0xFFu);
    }
    return out;
}

std::string Sha256::ToHex(const std::array<uint8_t, 32>& digest) {
    return BytesToHex(digest.data(), digest.size());
}

std::string Sha256::HashBytesHex(const uint8_t* data, size_t len) {
    Sha256 ctx;
    ctx.Update(data, len);
    return ToHex(ctx.Finalize());
}

std::optional<std::string> Sha256::HashFileHex(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return std::nullopt;
    }
    Sha256 ctx;
    std::vector<uint8_t> buf(65536);
    while (in.good()) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            ctx.Update(buf.data(), static_cast<size_t>(got));
        }
    }
    if (!in.eof()) {
        return std::nullopt;
    }
    return ToHex(ctx.Finalize());
}

// ======================== MD5 ========================

Md5::Md5() {
    state_ = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
}

void Md5::Transform(const uint8_t block[64]) {
    uint32_t M[16];
    for (int i = 0; i < 16; ++i) {
        M[i] = static_cast<uint32_t>(block[i * 4]) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
    }

    uint32_t A = state_[0];
    uint32_t B = state_[1];
    uint32_t C = state_[2];
    uint32_t D = state_[3];

    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t F = 0;
        uint32_t g = 0;
        if (i < 16) {
            F = (B & C) | ((~B) & D);
            g = i;
        } else if (i < 32) {
            F = (D & B) | ((~D) & C);
            g = (5 * i + 1) & 15u;
        } else if (i < 48) {
            F = B ^ C ^ D;
            g = (3 * i + 5) & 15u;
        } else {
            F = C ^ (B | (~D));
            g = (7 * i) & 15u;
        }
        F = F + A + kMd5K[i] + M[g];
        A = D;
        D = C;
        C = B;
        B = B + RotL32(F, kMd5S[i]);
    }

    state_[0] += A;
    state_[1] += B;
    state_[2] += C;
    state_[3] += D;
}

void Md5::Update(const uint8_t* data, size_t len) {
    if (finalized_ || len == 0) {
        return;
    }
    total_bits_ += static_cast<uint64_t>(len) * 8ULL;

    size_t offset = 0;
    if (buffer_len_ > 0) {
        const size_t need = 64 - buffer_len_;
        const size_t take = len < need ? len : need;
        std::memcpy(buffer_.data() + buffer_len_, data, take);
        buffer_len_ += take;
        offset += take;
        if (buffer_len_ == 64) {
            Transform(buffer_.data());
            buffer_len_ = 0;
        }
    }
    while (offset + 64 <= len) {
        Transform(data + offset);
        offset += 64;
    }
    if (offset < len) {
        buffer_len_ = len - offset;
        std::memcpy(buffer_.data(), data + offset, buffer_len_);
    }
}

std::array<uint8_t, 16> Md5::Finalize() {
    if (!finalized_) {
        buffer_[buffer_len_++] = 0x80u;
        if (buffer_len_ > 56) {
            std::memset(buffer_.data() + buffer_len_, 0, 64 - buffer_len_);
            Transform(buffer_.data());
            buffer_len_ = 0;
        }
        std::memset(buffer_.data() + buffer_len_, 0, 56 - buffer_len_);
        for (int i = 0; i < 8; ++i) {
            buffer_[static_cast<size_t>(56 + i)] =
                static_cast<uint8_t>((total_bits_ >> (i * 8)) & 0xFFu);
        }
        Transform(buffer_.data());
        finalized_ = true;
    }

    std::array<uint8_t, 16> out{};
    for (int i = 0; i < 4; ++i) {
        out[static_cast<size_t>(i * 4 + 0)] = static_cast<uint8_t>(state_[static_cast<size_t>(i)] & 0xFFu);
        out[static_cast<size_t>(i * 4 + 1)] = static_cast<uint8_t>((state_[static_cast<size_t>(i)] >> 8) & 0xFFu);
        out[static_cast<size_t>(i * 4 + 2)] = static_cast<uint8_t>((state_[static_cast<size_t>(i)] >> 16) & 0xFFu);
        out[static_cast<size_t>(i * 4 + 3)] = static_cast<uint8_t>((state_[static_cast<size_t>(i)] >> 24) & 0xFFu);
    }
    return out;
}

std::string Md5::ToHex(const std::array<uint8_t, 16>& digest) {
    return BytesToHex(digest.data(), digest.size());
}

std::string Md5::HashBytesHex(const uint8_t* data, size_t len) {
    Md5 ctx;
    ctx.Update(data, len);
    return ToHex(ctx.Finalize());
}

} // namespace calltap
