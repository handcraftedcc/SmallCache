#pragma once

#include <smallcache/codec.hpp>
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
// Ordered from exact to smallest. The order matches the Houdini preset menu.
enum class GeoPreset { Lossless, High, Balanced, Compact, Preview, Draft, Custom };

struct GeoSettings {
    double positionError = 0;
    double attributeError = 0;
    smallcache::SecondaryCompression compression = smallcache::SecondaryCompression::Zstandard;
    bool predictive = false;
    // Zstandard effort from 1 (fastest) to 9 (smallest, much slower). Used by the Zstandard and
    // rANS secondary codecs.
    int zstdLevel = 5;
};

GeoSettings geoSettings(GeoPreset preset);

// Storage of the Houdini attribute a numeric stream replaces. Float streams use Float32/Float16;
// integer streams are lossless and carried as int64 values.
enum class AttributeStorage : std::uint8_t { Float32, Float16, Int8, Int16, Int32, Int64, UInt8 };

struct FloatAttribute {
    AttributeOwner owner;
    std::string name;
    std::uint32_t tupleSize;
    std::uint64_t elements;
    AttributeStorage storage = AttributeStorage::Float32;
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

struct IntSource {
    FloatAttribute attribute;
    std::function<void(std::uint64_t, std::span<std::int64_t>)> read;
};

using IntSink = std::function<void(std::uint64_t, std::span<const std::int64_t>)>;
using IntAttributeSink = std::function<IntSink(const FloatAttribute&)>;

using Check = std::function<void()>;
using FloatSink = std::function<void(std::uint64_t, std::span<const float>)>;
using NativeSource = std::function<void(std::ostream&)>;
using NativeSink = std::function<void(std::span<const std::uint8_t>)>;
using AttributeSink = std::function<FloatSink(const FloatAttribute&)>;
using VertexOrderSink = std::function<void(std::span<const std::uint64_t>)>;

struct GeoLayout {
    std::vector<std::uint32_t> cornerPoints;
    std::uint32_t polygonWidth = 1;
    // Vertex count of every polygon in primitive order. Filled only when global vertex numbering
    // follows primitive traversal; empty otherwise (then only delta connectivity is possible).
    std::vector<std::uint32_t> polygonSizes;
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
                   const Check& check = {}, const GeoLayout& layout = {},
                   std::span<const IntSource> integers = {});
void readGeometry(const std::filesystem::path& path, const NativeSink& native,
                  const AttributeSink& attribute, const VertexOrderSink& vertexOrder = {},
                  const Check& check = {}, const GeoLayoutSink& layout = {},
                  const IntAttributeSink& integer = {});

struct GeoStreamInfo {
    std::string name;
    std::uint64_t storedBytes;
    std::optional<AttributeOwner> owner;
};

std::vector<GeoStreamInfo> geometryInfo(const std::filesystem::path& path);

} // namespace smallcache
