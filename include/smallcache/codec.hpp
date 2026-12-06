#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace smallcache {

// Rans (Geo only) is the dependency-free context-modelled rANS coder in entropy.cpp.
enum class SecondaryCompression : std::uint8_t { None = 0, LZ4 = 1, Zstandard = 2, Rans = 3 };

// Sets the Blosc compression level (1-9, default 5) used for Zstandard on Geo chunks written by
// the calling thread and returns the previous level. Blosc maps level n to Zstandard level 2n-1
// for n < 9 and to the maximum level for 9. VDB chunks are never affected.
int setGeoZstdLevel(int bloscLevel);
// Returns the calling thread's Geo Zstandard level.
int geoZstdLevel();

// Applies a Geo Zstandard level to the calling thread for the lifetime of the scope.
struct GeoZstdLevelScope {
    explicit GeoZstdLevelScope(int bloscLevel) : previous(setGeoZstdLevel(bloscLevel)) {}
    ~GeoZstdLevelScope() { setGeoZstdLevel(previous); }
    GeoZstdLevelScope(const GeoZstdLevelScope&) = delete;
    GeoZstdLevelScope& operator=(const GeoZstdLevelScope&) = delete;

private:
    int previous;
};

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

} // namespace smallcache
