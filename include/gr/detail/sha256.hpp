#pragma once

#include "../span.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace gr {

// Internal self-contained FIPS 180-4 SHA-256 implementation in pure C++17.
class Sha256 {
public:
    Sha256() noexcept { reset(); }

    void reset() noexcept {
        state_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        total_bytes_ = 0;
        buf_len_ = 0;
    }

    void update(const std::uint8_t* bytes, std::size_t len) noexcept {
        total_bytes_ += len;
        std::size_t pos = 0;
        if (buf_len_ > 0) {
            const std::size_t take = (64 - buf_len_ < len) ? (64 - buf_len_) : len;
            std::memcpy(buffer_.data() + buf_len_, bytes, take);
            buf_len_ += take;
            pos += take;
            if (buf_len_ == 64) {
                transform(buffer_.data());
                buf_len_ = 0;
            }
        }
        while (len - pos >= 64) {
            transform(bytes + pos);
            pos += 64;
        }
        if (pos < len) {
            buf_len_ = len - pos;
            std::memcpy(buffer_.data(), bytes + pos, buf_len_);
        }
    }

    void update(ByteSpan span) noexcept { update(span.data(), span.size()); }

    std::array<std::uint8_t, 32> finalize() noexcept {
        const std::uint64_t bit_len = total_bytes_ * 8;
        buffer_[buf_len_++] = 0x80u;
        if (buf_len_ > 56) {
            std::memset(buffer_.data() + buf_len_, 0, 64 - buf_len_);
            transform(buffer_.data());
            buf_len_ = 0;
        }
        std::memset(buffer_.data() + buf_len_, 0, 56 - buf_len_);
        for (int i = 0; i < 8; ++i) {
            buffer_[56 + i] = static_cast<std::uint8_t>((bit_len >> (56 - 8 * i)) & 0xffu);
        }
        transform(buffer_.data());
        buf_len_ = 0;
        std::array<std::uint8_t, 32> digest{};
        for (std::size_t i = 0; i < 8; ++i) {
            digest[4 * i + 0] = static_cast<std::uint8_t>((state_[i] >> 24) & 0xffu);
            digest[4 * i + 1] = static_cast<std::uint8_t>((state_[i] >> 16) & 0xffu);
            digest[4 * i + 2] = static_cast<std::uint8_t>((state_[i] >> 8) & 0xffu);
            digest[4 * i + 3] = static_cast<std::uint8_t>(state_[i] & 0xffu);
        }
        return digest;
    }

    std::string finalize_hex() {
        static constexpr char hex[] = "0123456789abcdef";
        const auto d = finalize();
        std::string out;
        out.reserve(64);
        for (std::uint8_t b : d) {
            out.push_back(hex[b >> 4]);
            out.push_back(hex[b & 0x0fu]);
        }
        return out;
    }

private:
    static constexpr std::uint32_t rotr(std::uint32_t x, unsigned n) noexcept {
        return (x >> n) | (x << (32 - n));
    }

    void transform(const std::uint8_t block[64]) noexcept {
        static constexpr std::uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        };
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[4 * i]) << 24) |
                   (static_cast<std::uint32_t>(block[4 * i + 1]) << 16) |
                   (static_cast<std::uint32_t>(block[4 * i + 2]) << 8) |
                   static_cast<std::uint32_t>(block[4 * i + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = h + S1 + ch + k[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::uint64_t total_bytes_{0};
    std::size_t buf_len_{0};
};

inline std::string sha256_hex(ByteSpan data) {
    Sha256 hasher;
    hasher.update(data);
    return hasher.finalize_hex();
}

inline std::string sha256_file_hex(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open file for sha256: " + path.string());
    Sha256 hasher;
    std::array<std::uint8_t, 65536> buf{};
    while (in) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got > 0) hasher.update(buf.data(), got);
    }
    if (in.bad()) throw std::runtime_error("I/O error reading file for sha256: " + path.string());
    return hasher.finalize_hex();
}

} // namespace gr
