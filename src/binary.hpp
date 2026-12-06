#pragma once

#include <smallcache/codec.hpp>
#include <bit>
#include <stdexcept>
#include <type_traits>

namespace smallcache {

template<class T> void put(Bytes& out, T value)
{
    using U = std::conditional_t<sizeof(T) == 4, std::uint32_t,
              std::conditional_t<sizeof(T) == 8, std::uint64_t,
              std::conditional_t<sizeof(T) == 2, std::uint16_t, std::uint8_t>>>;
    auto bits = std::bit_cast<U>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
    }
}

inline std::span<const std::uint8_t> take(std::span<const std::uint8_t>& in, std::size_t size)
{
    if (size > in.size()) throw std::runtime_error("Truncated SmallCache record");
    const auto result = in.first(size);
    in = in.subspan(size);
    return result;
}

template<class T> T get(std::span<const std::uint8_t>& in)
{
    const auto bytes = take(in, sizeof(T));
    using U = std::conditional_t<sizeof(T) == 4, std::uint32_t,
              std::conditional_t<sizeof(T) == 8, std::uint64_t,
              std::conditional_t<sizeof(T) == 2, std::uint16_t, std::uint8_t>>>;
    std::uint64_t bits = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        bits |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    }
    return std::bit_cast<T>(static_cast<U>(bits));
}

inline bool sameFloat(float a, float b)
{
    return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
}

} // namespace smallcache
