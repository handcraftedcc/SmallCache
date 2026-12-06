#include <smallcache/codec.hpp>
#include "binary.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace smallcache {
namespace {

constexpr unsigned constant = 1;
constexpr unsigned preserveZero = 1;
constexpr unsigned preserveBackground = 2;

unsigned levels(unsigned bits, unsigned flags)
{
    return (1u << bits) - 1 - std::popcount(flags);
}

float reconstruct(unsigned code, unsigned top, unsigned flags, float low, float high,
                  float background)
{
    if (code == 0) return low;
    if (code == top) return high;
    if (code <= top) {
        return static_cast<float>(low + code * ((double(high) - low) / top));
    }
    if ((flags & preserveZero) && code == top + 1) return 0.0f;
    return background;
}

} // namespace

void validateQuality(const Quality& quality)
{
    switch (quality.precision) {
    case Precision::Adaptive: case Precision::Q4: case Precision::Q8:
    case Precision::Q16: case Precision::Raw:
        break;
    default:
        throw std::invalid_argument("Invalid SmallCache precision");
    }
    if (!std::isfinite(quality.absoluteError) || quality.absoluteError < 0 ||
        !std::isfinite(quality.relativeError) || quality.relativeError < 0) {
        throw std::invalid_argument("SmallCache error tolerances must be finite and nonnegative");
    }
    switch (quality.codec) {
    case Codec::Quantization: case Codec::Wavelet:
        break;
    case Codec::ZfpRate:
        if (!(quality.zfpRate >= 1 && quality.zfpRate <= 32)) {
            throw std::invalid_argument("ZFP rate must be between 1 and 32 bits per voxel");
        }
        break;
    case Codec::ZfpAccuracy:
        if (!(quality.zfpAccuracy > 0) || !std::isfinite(quality.zfpAccuracy)) {
            throw std::invalid_argument("ZFP accuracy must be finite and positive");
        }
        break;
    default:
        throw std::invalid_argument("Invalid SmallCache codec");
    }
}

void encodeComponent(Bytes& output, std::span<const float> samples, float background,
                     const Quality& quality)
{
    if (samples.size() > leafSize) throw std::invalid_argument("SmallCache block exceeds leaf size");
    if (samples.empty()) return;
    const auto first = samples.front();
    bool uniform = true;
    bool finite = true;
    bool negativeZero = false;
    bool hasZero = false;
    bool hasBackground = false;
    float low = first;
    float high = first;
    for (const float value : samples) {
        uniform &= sameFloat(first, value);
        finite &= std::isfinite(value);
        negativeZero |= sameFloat(value, -0.0f);
        hasZero |= sameFloat(value, 0.0f);
        hasBackground |= sameFloat(value, background);
        low = std::min(low, value);
        high = std::max(high, value);
    }
    if (uniform) {
        put(output, std::uint8_t{constant});
        put(output, first);
        return;
    }

    unsigned flags = 0;
    if (hasZero && low != 0 && high != 0) flags |= preserveZero;
    if (hasBackground && background != 0 && background != low && background != high) {
        flags |= preserveBackground;
    }
    unsigned bits = static_cast<unsigned>(quality.precision);
    const double range = double(high) - low;
    if (!finite || negativeZero || !(range > 0)) bits = 32;
    if (bits == 0) {
        const double maxAbs = std::max(std::abs(double(low)), std::abs(double(high)));
        const double allowed = std::max(double(quality.absoluteError),
                                        quality.relativeError * maxAbs);
        const double rounding = std::max(double(std::numeric_limits<float>::denorm_min()),
                                         maxAbs * std::numeric_limits<float>::epsilon());
        bits = 32;
        for (const unsigned candidate : {4u, 8u, 16u}) {
            if (range / (2 * levels(candidate, flags)) + rounding <= allowed) {
                bits = candidate;
                break;
            }
        }
    }
    const std::size_t packedSize = (samples.size() * bits + 7) / 8;
    if (bits == 32 || packedSize + 9 >= samples.size_bytes()) {
        put(output, std::uint8_t{32});
        for (const float value : samples) put(output, value);
        return;
    }

    put(output, static_cast<std::uint8_t>(bits));
    put(output, static_cast<std::uint8_t>(flags));
    put(output, low);
    put(output, high);
    const auto top = levels(bits, flags);
    const double scale = top / range;
    unsigned word = 0;
    unsigned inWord = 0;
    for (const float value : samples) {
        unsigned code = static_cast<unsigned>((double(value) - low) * scale + 0.5);
        if ((flags & preserveZero) && value == 0) code = top + 1;
        if ((flags & preserveBackground) && value == background) code = (1u << bits) - 1;
        word |= code << inWord;
        inWord += bits;
        while (inWord >= 8) {
            put(output, static_cast<std::uint8_t>(word));
            word >>= 8;
            inWord -= 8;
        }
    }
    if (inWord) put(output, static_cast<std::uint8_t>(word));
}

void decodeComponent(std::span<const std::uint8_t>& input, std::span<float> samples,
                     float background)
{
    if (samples.size() > leafSize) throw std::invalid_argument("SmallCache block exceeds leaf size");
    if (samples.empty()) return;
    const auto bits = get<std::uint8_t>(input);
    if (bits == constant) {
        std::ranges::fill(samples, get<float>(input));
        return;
    }
    if (bits == 32) {
        for (float& value : samples) value = get<float>(input);
        return;
    }
    if (bits != 4 && bits != 8 && bits != 16) throw std::runtime_error("Invalid SmallCache block mode");
    const auto flags = get<std::uint8_t>(input);
    const auto low = get<float>(input);
    const auto high = get<float>(input);
    if (flags > 3 || !std::isfinite(low) || !std::isfinite(high) || low >= high) {
        throw std::runtime_error("Invalid SmallCache quantization range");
    }
    const auto top = levels(bits, flags);
    const auto mask = (1u << bits) - 1;
    auto packed = take(input, (samples.size() * bits + 7) / 8);
    unsigned word = 0;
    unsigned inWord = 0;
    for (float& value : samples) {
        while (inWord < bits) {
            word |= unsigned(get<std::uint8_t>(packed)) << inWord;
            inWord += 8;
        }
        value = reconstruct(word & mask, top, flags, low, high, background);
        word >>= bits;
        inWord -= bits;
    }
}

} // namespace smallcache
