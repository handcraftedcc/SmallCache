#include "spatial.hpp"
#include "binary.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace smallcache {
namespace {

constexpr std::uint8_t zfpRateMode = 33, zfpAccuracyMode = 34, haarMode = 35;

void validateIndices(std::span<const std::uint16_t> active)
{
    if (!active.empty() && (active.back() >= leafSize ||
        std::adjacent_find(active.begin(), active.end(), std::greater_equal<>{}) != active.end())) {
        throw std::invalid_argument("Invalid SmallCache spatial sample indices");
    }
}

} // namespace

bool usesSpatialCodec(const Quality& quality)
{
    return quality.codec != Codec::Quantization && quality.precision == Precision::Adaptive;
}

bool isSpatialMode(std::uint8_t mode)
{
    return mode >= zfpRateMode && mode <= haarMode;
}

void encodeSpatialComponent(Bytes& out, SpatialBlock samples, std::span<const std::uint16_t> active,
                            float background, const Quality& quality)
{
    validateIndices(active);
    if (active.empty()) return;
    const auto fallback = [&] {
        SpatialBlock packed;
        std::size_t count = 0;
        for (auto i : active) packed[count++] = samples[i];
        auto quantization = quality;
        quantization.codec = Codec::Quantization;
        if (quality.codec == Codec::ZfpRate) quantization.precision = Precision::Raw;
        if (quality.codec == Codec::ZfpAccuracy) {
            quantization.absoluteError = quality.zfpAccuracy;
            quantization.relativeError = 0;
        }
        encodeComponent(out, std::span(packed).first(count), background, quantization);
    };
    if (!usesSpatialCodec(quality)) return fallback();

    const auto first = samples[active.front()];
    bool uniform = true;
    double maxAbs = 0;
    std::array<std::uint16_t, leafSize> exact;
    std::size_t exactCount = 0;
    for (auto i : active) {
        const auto value = samples[i];
        if (!std::isfinite(value) ||
            (quality.codec != Codec::Wavelet &&
             (std::abs(value) > std::numeric_limits<float>::max() / 16 ||
              std::fpclassify(value) == FP_SUBNORMAL))) {
            return fallback();
        }
        uniform &= sameFloat(value, first);
        maxAbs = std::max(maxAbs, std::abs(double(value)));
        // High bits store +0, -0, or the exact background, respectively.
        if (value == 0) exact[exactCount++] = i | (std::signbit(value) ? 512 : 0);
        else if (sameFloat(value, background)) exact[exactCount++] = i | 1024;
    }
    if (uniform) return fallback();

    // Keep the inactive lattice independent of any supplied inactive values.
    if (active.size() != leafSize) {
        std::size_t next = 0;
        for (auto i : active) {
            std::fill(samples.begin() + next, samples.begin() + i, 0.0f);
            next = i + 1;
        }
        std::fill(samples.begin() + next, samples.end(), 0.0f);
    }
    thread_local Bytes payload;
    payload.clear();
    std::uint8_t mode = 0;
    if (quality.codec == Codec::Wavelet) {
        mode = haarMode;
        const auto tolerance = std::max(double(quality.absoluteError), quality.relativeError * maxAbs);
        if (!encodeWavelet(payload, samples, active, background, tolerance)) return fallback();
    } else {
        const bool rate = quality.codec == Codec::ZfpRate;
        mode = rate ? zfpRateMode : zfpAccuracyMode;
        if (!encodeZfp(payload, samples, quality.codec, rate ? quality.zfpRate : quality.zfpAccuracy)) {
            return fallback();
        }
    }
    if (4 + 2 * exactCount + payload.size() >= active.size_bytes() * 2) return fallback();

    put(out, mode);
    put(out, static_cast<std::uint16_t>(payload.size()));
    put(out, static_cast<std::uint16_t>(exactCount));
    for (std::size_t i = 0; i < exactCount; ++i) put(out, exact[i]);
    out.insert(out.end(), payload.begin(), payload.end());
}

void decodeSpatialComponent(std::span<const std::uint8_t>& in, SpatialBlock& samples,
                            std::span<const std::uint16_t> active, float background)
{
    validateIndices(active);
    const auto mode = get<std::uint8_t>(in);
    const auto bytes = get<std::uint16_t>(in);
    const auto exactCount = get<std::uint16_t>(in);
    if (!isSpatialMode(mode) || !bytes || bytes >= leafSize * sizeof(float) || exactCount > active.size()) {
        throw std::runtime_error("Invalid SmallCache spatial record");
    }
    auto exact = take(in, exactCount * sizeof(std::uint16_t));
    const auto payload = take(in, bytes);
    if (mode == haarMode) decodeWavelet(payload, samples, active);
    else decodeZfp(payload, samples, mode == zfpRateMode ? Codec::ZfpRate : Codec::ZfpAccuracy);

    auto entries = active.begin();
    for (unsigned i = 0; i < exactCount; ++i) {
        const auto code = get<std::uint16_t>(exact);
        const auto index = code & 511;
        const auto kind = code >> 9;
        entries = std::lower_bound(entries, active.end(), index);
        if (kind > 2 || entries == active.end() || *entries != index) {
            throw std::runtime_error("Invalid SmallCache exact sample");
        }
        samples[index] = kind == 2 ? background : kind == 1 ? -0.0f : 0.0f;
        ++entries;
    }
    for (auto index : active) {
        if (!std::isfinite(samples[index])) throw std::runtime_error("Non-finite SmallCache reconstruction");
    }
}

} // namespace smallcache
