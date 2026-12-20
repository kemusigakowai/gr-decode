#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace gr {

// Lightweight C++17 non-owning contiguous view replacing C++20 std::span.
template <class T>
class Span {
public:
    using element_type = T;
    using value_type = std::remove_cv_t<T>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using pointer = T*;
    using const_pointer = const T*;
    using reference = T&;
    using iterator = T*;

    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    constexpr Span() noexcept : data_(nullptr), size_(0) {}
    constexpr Span(T* ptr, std::size_t count) noexcept : data_(ptr), size_(count) {}
    constexpr Span(T* first, T* last) noexcept
        : data_(first), size_(static_cast<std::size_t>(last - first)) {}

    template <std::size_t N>
    constexpr Span(T (&arr)[N]) noexcept : data_(arr), size_(N) {}

    template <class U, std::size_t N,
              std::enable_if_t<std::is_convertible_v<U (*)[], T (*)[]>, int> = 0>
    constexpr Span(std::array<U, N>& arr) noexcept : data_(arr.data()), size_(N) {}

    template <class U, std::size_t N,
              std::enable_if_t<std::is_convertible_v<const U (*)[], T (*)[]>, int> = 0>
    constexpr Span(const std::array<U, N>& arr) noexcept : data_(arr.data()), size_(N) {}

    template <class U, class Alloc,
              std::enable_if_t<std::is_convertible_v<U (*)[], T (*)[]>, int> = 0>
    Span(std::vector<U, Alloc>& vec) noexcept : data_(vec.data()), size_(vec.size()) {}

    template <class U, class Alloc,
              std::enable_if_t<std::is_convertible_v<const U (*)[], T (*)[]>, int> = 0>
    Span(const std::vector<U, Alloc>& vec) noexcept : data_(vec.data()), size_(vec.size()) {}

    template <class U,
              std::enable_if_t<std::is_convertible_v<U (*)[], T (*)[]>, int> = 0>
    constexpr Span(const Span<U>& other) noexcept : data_(other.data()), size_(other.size()) {}

    constexpr T* data() const noexcept { return data_; }
    constexpr std::size_t size() const noexcept { return size_; }
    constexpr std::size_t size_bytes() const noexcept { return size_ * sizeof(T); }
    constexpr bool empty() const noexcept { return size_ == 0; }

    constexpr T& operator[](std::size_t idx) const noexcept { return data_[idx]; }
    constexpr T& front() const noexcept { return data_[0]; }
    constexpr T& back() const noexcept { return data_[size_ - 1]; }

    constexpr iterator begin() const noexcept { return data_; }
    constexpr iterator end() const noexcept { return data_ + size_; }

    constexpr Span<T> first(std::size_t count) const {
        if (count > size_) throw std::out_of_range("gr::Span::first count out of range");
        return Span<T>(data_, count);
    }

    constexpr Span<T> last(std::size_t count) const {
        if (count > size_) throw std::out_of_range("gr::Span::last count out of range");
        return Span<T>(data_ + (size_ - count), count);
    }

    constexpr Span<T> subspan(std::size_t offset, std::size_t count = npos) const {
        if (offset > size_) throw std::out_of_range("gr::Span::subspan offset out of range");
        const std::size_t rem = size_ - offset;
        if (count == npos) return Span<T>(data_ + offset, rem);
        if (count > rem) throw std::out_of_range("gr::Span::subspan count out of range");
        return Span<T>(data_ + offset, count);
    }

private:
    T* data_;
    std::size_t size_;
};

using ByteSpan = Span<const std::uint8_t>;
using MutableByteSpan = Span<std::uint8_t>;

} // namespace gr
