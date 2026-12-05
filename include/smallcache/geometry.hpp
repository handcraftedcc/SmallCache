#pragma once

#include <fastvdb/codec.hpp>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace smallcache {

enum class AttributeOwner : std::uint8_t { Point = 1, Vertex, Primitive, Detail };
enum class GeoPreset { Lossless, Fast, Production, Balanced, Compact, Preview, Custom };

struct GeoSettings {
    double positionError = 0;
    double attributeError = 0;
    fastvdb::SecondaryCompression compression = fastvdb::SecondaryCompression::Zstandard;
    bool experimental = false;
};

GeoSettings geoSettings(GeoPreset preset);

struct FloatAttribute {
    AttributeOwner owner;
    std::string name;
    std::uint32_t tupleSize;
    std::uint64_t elements;
};

struct FloatError {
    double absolute = 0;
    double relative = 0;

    bool isValid() const;
};

struct FloatSource {
    FloatAttribute attribute;
    FloatError error;
    std::function<void(std::uint64_t, std::span<float>)> read;
};

using Check = std::function<void()>;
using FloatSink = std::function<void(std::uint64_t, std::span<const float>)>;
using NativeSource = std::function<void(std::ostream&)>;
using NativeSink = std::function<void(std::span<const std::uint8_t>)>;
using AttributeSink = std::function<FloatSink(const FloatAttribute&)>;
using VertexOrderSink = std::function<void(std::span<const std::uint64_t>)>;

struct GeoLayout {
    std::vector<std::uint32_t> cornerPoints;
    std::uint32_t polygonWidth = 1;
    // Positions returned by the reader are always in original point order.
    std::vector<std::int32_t> positions;
    double positionStep = 0;
    std::vector<std::uint32_t> spatialOrder;
    std::vector<std::int32_t> pointUV;
    std::vector<std::uint32_t> seamCorners;
    std::vector<std::int32_t> seamUV;
    std::uint32_t uvWidth = 0;
    double uvStep = 0;

    bool empty() const { return cornerPoints.empty() && positions.empty() && pointUV.empty(); }
};

using GeoLayoutSink = std::function<void(const GeoLayout&)>;

void writeGeometry(const std::filesystem::path& path, const GeoSettings& settings,
                   std::span<const FloatSource> attributes, const NativeSource& native,
                   std::span<const std::uint64_t> vertexOrder = {},
                   const Check& check = {}, const GeoLayout& layout = {});
void readGeometry(const std::filesystem::path& path, const NativeSink& native,
                  const AttributeSink& attribute, const VertexOrderSink& vertexOrder = {},
                  const Check& check = {}, const GeoLayoutSink& layout = {});

struct GeoStreamInfo {
    std::string name;
    std::uint64_t storedBytes;
    std::optional<AttributeOwner> owner;
};

std::vector<GeoStreamInfo> geometryInfo(const std::filesystem::path& path);

} // namespace smallcache
