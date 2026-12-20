#pragma once

#include "../endian.hpp"
#include <cstdint>
#include <cstring>
#include <vector>

// Layout of an unfiltered AMANEQ chunk (GRD1 revision 3).
// Revision 3 omits redundant heartbeat flags per event. Counts and FEM types stay unfiltered.
namespace gr::detail::split3 {
using U = std::uint32_t;
using B = std::uint8_t;
inline constexpr std::size_t event_bytes = 84;
inline constexpr std::size_t target = 6u << 20;

inline bool valid_layout(ByteSpan in) {
    if (in.size() < 12) return false;
    const auto e = read_le<U>(in, 0), b = read_le<U>(in, 4), n = read_le<U>(in, 8);
    return 12ull + event_bytes * std::uint64_t(e) + 6ull * b + 24ull * n == in.size();
}

// Helpers below are only used after the column bounds have been validated.
template <class T>
inline T get(const B* p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
#else
    T v = 0;
    for (unsigned j = 0; j < sizeof(T); ++j) v |= T(p[j]) << (8 * j);
    return v;
#endif
}

template <class T>
inline void put(B* p, T v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    std::memcpy(p, &v, sizeof v);
#else
    for (unsigned j = 0; j < sizeof(T); ++j) p[j] = B(v >> (8 * j));
#endif
}

template <bool Inverse, class T>
inline void difference(B* p, U count) {
    T last = 0;
    for (U i = 0; i < count; ++i, p += sizeof(T)) {
        const T x = get<T>(p);
        const T y = Inverse ? x + last : x - last;
        put(p, y);
        last = Inverse ? y : x;
    }
}

inline U plane_read(const B* p, U n) {
    return U(p[0]) | U(p[n]) << 8 | U(p[2 * n]) << 16 | U(p[3 * n]) << 24;
}

inline void plane_write(B* p, U n, U value) {
    for (unsigned i = 0; i < 4; ++i) p[i * n] = B(value >> (8 * i));
}

// The caller checks the 64 MiB limit. All residuals use unsigned modular arithmetic.
template <bool Inverse>
inline bool transform(ByteSpan in, std::vector<B>& out) {
    if (!valid_layout(in)) return false;
    const U e = read_le<U>(in, 0), n = read_le<U>(in, 8);
    const auto hit_start = in.size() - 24 * n;
    out.resize(in.size());
    std::memcpy(out.data(), in.data(), hit_start + 12 * n);
    B* meta = out.data() + 12;
    for (U k : {0, 8, 16, 24, 44}) difference<Inverse, std::uint64_t>(meta + k * e, e);
    for (U k : {32, 39}) difference<Inverse, U>(meta + k * e, e);
    const auto* types = in.data() + hit_start + 4 * n;
    const auto* src = in.data() + hit_start + 12 * n;
    auto* dst = out.data() + hit_start + 12 * n;
    U low = 0, other = 0;
    for (U i = 0; i < n; ++i) other += get<std::uint16_t>(types + 2 * i) == 6;
    U i = 0;
    for (U j = 0; j < e; ++j) {
        const U count = get<U>(meta + 80 * e + 4 * j);
        if (count > n - i) return false;
        const bool trigger = meta[43 * e + j] != 0;
        const U tick = get<U>(meta + 56 * e + 4 * j);
        const U bias = trigger ? 0 : 96;
        U previous = 0;
        for (U k = 0; k < count; ++k, ++i) {
            const auto type = get<std::uint16_t>(types + 2 * i);
            const U slot = type == 6 ? low++ : other++;
            U prediction = previous;
            if (trigger && type == 6) prediction = (tick << 2) - 208u;
            if (trigger && (type == 5 || type == 7)) prediction = tick << 12;
            if constexpr (Inverse) {
                previous = plane_read(src + slot, n) + prediction;
                put(dst + 4 * i, previous);
                put(dst + 4 * n + 4 * i, plane_read(src + 4 * n + slot, n) + bias);
                put(dst + 8 * n + 4 * i, plane_read(src + 8 * n + i, n) + k);
            } else {
                previous = get<U>(src + 4 * i);
                plane_write(dst + slot, n, previous - prediction);
                plane_write(dst + 4 * n + slot, n, get<U>(src + 4 * n + 4 * i) - bias);
                plane_write(dst + 8 * n + i, n, get<U>(src + 8 * n + 4 * i) - k);
            }
        }
    }
    return i == n;
}
} // namespace gr::detail::split3
