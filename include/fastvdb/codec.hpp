#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace fastvdb {

enum class SecondaryCompression : std::uint8_t { None = 0, LZ4 = 1, Zstandard = 2 };

inline constexpr std::size_t leafSize = 512;
using Bytes = std::vector<std::uint8_t>;

enum class Precision : std::uint8_t { Adaptive = 0, Q4 = 4, Q8 = 8, Q16 = 16, Raw = 32 };
enum class Codec { Quantization, ZfpRate, ZfpAccuracy, Wavelet };

struct Quality {
    Precision precision = Precision::Adaptive;
    float absoluteError = 0.000001f;
    float relativeError = 0.003f;
    Codec codec = Codec::Quantization;
    float zfpRate = 4.0f;
    float zfpAccuracy = 0.001f;
};

using SpatialBlock = std::array<float, leafSize>;

void validateQuality(const Quality& quality);
void encodeComponent(Bytes& output, std::span<const float> samples, float background,
                     const Quality& quality);
void decodeComponent(std::span<const std::uint8_t>& input, std::span<float> samples,
                     float background);
bool usesSpatialCodec(const Quality& quality);
bool isSpatialMode(std::uint8_t mode);
void encodeSpatialComponent(Bytes& output, SpatialBlock samples, std::span<const std::uint16_t> active,
                            float background, const Quality& quality);
void decodeSpatialComponent(std::span<const std::uint8_t>& input, SpatialBlock& samples,
                            std::span<const std::uint16_t> active, float background);

} // namespace fastvdb
