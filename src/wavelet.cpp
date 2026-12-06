#include "spatial.hpp"
#include "binary.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace smallcache {
namespace {

using Coefficients = std::array<double, leafSize>;
constexpr auto floatLimit = double(std::numeric_limits<float>::max());

void haarAxis(Coefficients& values, int size, int axis, bool inverse)
{
    constexpr std::array strides{64, 8, 1};
    const auto stride = strides[axis];
    const auto outer = strides[(axis + 1) % 3];
    const auto inner = strides[(axis + 2) % 3];
    const auto half = size / 2;
    for (int a = 0; a < size; ++a) {
        for (int b = 0; b < size; ++b) {
            auto* line = values.data() + a * outer + b * inner;
            std::array<double, 8> result;
            for (int i = 0; i < half; ++i) {
                if (inverse) {
                    const auto average = line[i * stride];
                    const auto detail = line[(i + half) * stride];
                    result[2 * i] = average + detail;
                    result[2 * i + 1] = average - detail;
                } else {
                    const auto first = line[(2 * i) * stride];
                    const auto second = line[(2 * i + 1) * stride];
                    result[i] = (first + second) * 0.5;
                    result[i + half] = (first - second) * 0.5;
                }
            }
            for (int i = 0; i < size; ++i) line[i * stride] = result[i];
        }
    }
}

void inverseHaar(Coefficients& values)
{
    for (int size = 2; size <= 8; size *= 2) {
        for (int axis = 2; axis >= 0; --axis) haarAxis(values, size, axis, true);
    }
}

unsigned bandWeight(unsigned i)
{
    const unsigned axes = (i >> 6) | ((i >> 3) & 7) | (i & 7);
    return axes & 4 ? 4 : axes & 2 ? 2 : 1;
}

void putCoefficient(Bytes& out, std::int32_t value)
{
    auto code = value < 0 ? std::uint32_t(-2 * std::int64_t(value) - 1) : std::uint32_t(value) * 2;
    while (code >= 128) {
        put(out, std::uint8_t((code & 127) | 128));
        code >>= 7;
    }
    put(out, std::uint8_t(code));
}

std::int32_t getCoefficient(std::span<const std::uint8_t>& in)
{
    std::uint32_t code = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
        const auto byte = get<std::uint8_t>(in);
        if (shift == 28 && byte > 15) break;
        code |= std::uint32_t(byte & 127) << shift;
        if (!(byte & 128)) {
            const auto magnitude = std::int64_t(code >> 1);
            return std::int32_t(code & 1 ? -magnitude - 1 : magnitude);
        }
    }
    throw std::runtime_error("Invalid SmallCache wavelet coefficient");
}

} // namespace

bool encodeWavelet(Bytes& out, const SpatialBlock& block, std::span<const std::uint16_t> active,
                   float background, double tolerance)
{
    const auto initialStep = tolerance / 7;
    if (!(initialStep > 0) || initialStep > floatLimit) return false;
    float step = static_cast<float>(initialStep);

    Coefficients transformed;
    std::ranges::copy(block, transformed.begin());
    for (int size = 8; size >= 2; size /= 2) {
        for (int axis = 0; axis < 3; ++axis) haarAxis(transformed, size, axis, false);
    }

    std::array<std::int32_t, leafSize> codes;
    for (unsigned attempt = 0; attempt < 3; ++attempt, step *= 0.5f) {
        if (!(step > 0)) return false;
        Coefficients restored;
        restored[0] = transformed[0];
        for (unsigned i = 1; i < leafSize; ++i) {
            const auto localStep = double(step) * bandWeight(i);
            const auto rounded = std::round(transformed[i] / localStep);
            if (std::abs(rounded) > std::numeric_limits<std::int32_t>::max()) return false;
            codes[i] = static_cast<std::int32_t>(rounded);
            restored[i] = rounded * localStep;
        }
        inverseHaar(restored);
        const auto withinTolerance = [&](unsigned i) {
            if (!std::isfinite(restored[i]) || std::abs(restored[i]) > floatLimit) return false;
            if (block[i] == 0 || sameFloat(block[i], background)) return true;
            const auto reconstructed = static_cast<float>(restored[i]);
            return std::abs(double(block[i]) - reconstructed) <= tolerance;
        };
        if (!std::ranges::all_of(active, withinTolerance)) continue;

        put(out, step);
        put(out, transformed[0]);
        const auto maskOffset = out.size();
        out.resize(maskOffset + 64, 0);
        for (unsigned i = 1; i < leafSize; ++i) {
            if (!codes[i]) continue;
            out[maskOffset + i / 8] |= std::uint8_t(1u << (i % 8));
            putCoefficient(out, codes[i]);
        }
        return true;
    }
    return false;
}

void decodeWavelet(std::span<const std::uint8_t> in, SpatialBlock& block,
                   std::span<const std::uint16_t> active)
{
    const auto step = get<float>(in);
    const auto dc = get<double>(in);
    auto mask = take(in, 64);
    if (!(step > 0) || !std::isfinite(step) || !std::isfinite(dc) || (mask[0] & 1)) {
        throw std::runtime_error("Invalid SmallCache wavelet record");
    }
    Coefficients restored{};
    restored[0] = dc;
    for (unsigned i = 1; i < leafSize; ++i) {
        if ((mask[i / 8] >> (i % 8)) & 1) {
            restored[i] = double(getCoefficient(in)) * step * bandWeight(i);
        }
    }
    if (!in.empty()) throw std::runtime_error("Trailing SmallCache wavelet data");
    inverseHaar(restored);
    for (auto i : active) {
        if (!std::isfinite(restored[i]) || std::abs(restored[i]) > floatLimit) {
            throw std::runtime_error("SmallCache wavelet sample exceeds the float32 range");
        }
        block[i] = static_cast<float>(restored[i]);
    }
}

} // namespace smallcache
