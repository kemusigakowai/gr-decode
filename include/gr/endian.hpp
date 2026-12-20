#pragma once

#include "span.hpp"
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace gr {

template <class T>
constexpr T read_le(ByteSpan data, std::size_t pos) {
    static_assert(std::is_unsigned_v<T>, "read_le requires an unsigned integer type");
    if (pos > data.size() || data.size() - pos < sizeof(T)) {
        throw std::runtime_error("incomplete little-endian integer read");
    }
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        value |= static_cast<T>(data[pos + i]) << (8 * i);
    }
    return value;
}

template <class T>
constexpr T read_be(ByteSpan data, std::size_t pos) {
    static_assert(std::is_unsigned_v<T>, "read_be requires an unsigned integer type");
    if (pos > data.size() || data.size() - pos < sizeof(T)) {
        throw std::runtime_error("incomplete big-endian integer read");
    }
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        value = static_cast<T>((value << 8) | static_cast<T>(data[pos + i]));
    }
    return value;
}

template <class T>
inline void append_le(std::vector<std::uint8_t>& out, T value) {
    static_assert(std::is_unsigned_v<T>, "append_le requires an unsigned integer type");
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xffu));
    }
}

template <class T>
inline void append_be(std::vector<std::uint8_t>& out, T value) {
    static_assert(std::is_unsigned_v<T>, "append_be requires an unsigned integer type");
    for (std::size_t i = sizeof(T); i > 0; --i) {
        out.push_back(static_cast<std::uint8_t>((value >> (8 * (i - 1))) & 0xffu));
    }
}

constexpr std::uint64_t magic64_le(std::string_view name) noexcept {
    std::uint64_t value = 0;
    const std::size_t n = name.size() < 8 ? name.size() : 8;
    for (std::size_t i = 0; i < n; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(name[i])) << (8 * i);
    }
    return value;
}

} // namespace gr
