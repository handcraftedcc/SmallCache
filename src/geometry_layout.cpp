#include "geometry_layout.hpp"
#include "binary.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace smallcache {
namespace {

using namespace fastvdb;

constexpr std::size_t valuesPerChunk = 256 * 1024;
constexpr std::size_t positionWidth = 3;

void requireLayout(bool valid)
{
    if (!valid) throw std::runtime_error("Invalid SmallCache experimental geometry layout");
}

std::uint32_t zigzag(std::uint32_t value)
{
    return (value << 1) ^ (0u - (value >> 31));
}

std::uint32_t unzigzag(std::uint32_t value)
{
    return (value >> 1) ^ (0u - (value & 1));
}

template<class T>
std::vector<Chunk> encode(ChunkKind kind, std::span<const T> values, std::uint32_t columns,
                          bool delta, SecondaryCompression compression, const Check& check)
{
    requireLayout(columns > 0 && columns <= valuesPerChunk && values.size() % columns == 0);
    std::vector<Chunk> chunks;
    const auto stride = valuesPerChunk - valuesPerChunk % columns;
    for (std::size_t offset = 0; offset < values.size(); offset += stride) {
        if (check) check();
        const auto count = std::min(stride, values.size() - offset);
        std::vector<std::uint32_t> codes;
        codes.reserve(count);
        std::uint32_t largest = 0;
        for (std::uint32_t component = 0; component < columns; ++component) {
            std::uint32_t prior = 0;
            for (std::size_t row = component; row < count; row += columns) {
                const auto value = std::bit_cast<std::uint32_t>(values[offset + row]);
                const auto code = delta ? zigzag(value - prior) : value;
                codes.push_back(code);
                largest = std::max(largest, code);
                prior = value;
            }
        }
        const unsigned width = largest <= 0xff ? 1 : largest <= 0xffff ? 2 : 4;
        Bytes bytes;
        bytes.reserve(count * width);
        for (const auto code : codes) {
            if (width == 1) put(bytes, static_cast<std::uint8_t>(code));
            else if (width == 2) put(bytes, static_cast<std::uint16_t>(code));
            else put(bytes, code);
        }
        chunks.push_back(pack(kind, static_cast<std::uint32_t>(count), std::move(bytes), compression, width));
    }
    return chunks;
}

template<class T>
void decode(Chunk chunk, std::vector<T>& values, std::uint32_t columns, bool delta)
{
    const auto count = chunk.count;
    const auto width = chunk.rawSize / count;
    requireLayout(count <= valuesPerChunk && columns > 0 && count % columns == 0 &&
                  (width == 1 || width == 2 || width == 4) && chunk.rawSize == width * count);
    const auto bytes = unpack(std::move(chunk));
    std::span<const std::uint8_t> input(bytes);
    const auto offset = values.size();
    values.resize(offset + count);
    for (std::uint32_t component = 0; component < columns; ++component) {
        std::uint32_t prior = 0;
        for (std::size_t row = component; row < count; row += columns) {
            const std::uint32_t code = width == 1 ? get<std::uint8_t>(input)
                : width == 2 ? get<std::uint16_t>(input) : get<std::uint32_t>(input);
            const auto value = delta ? prior + unzigzag(code) : code;
            values[offset + row] = std::bit_cast<T>(value);
            prior = value;
        }
    }
}

std::vector<std::uint32_t> firstUse(std::span<const std::uint32_t> corners, std::size_t points)
{
    requireLayout(points <= std::numeric_limits<std::uint32_t>::max());
    std::vector<std::uint8_t> seen(points);
    std::vector<std::uint32_t> order;
    order.reserve(points);
    for (const auto point : corners) {
        requireLayout(point < points);
        if (!seen[point]) {
            order.push_back(point);
            seen[point] = 1;
        }
    }
    for (std::size_t i = 0; i < points; ++i) {
        if (!seen[i]) order.push_back(static_cast<std::uint32_t>(i));
    }
    return order;
}

std::vector<std::int32_t> gatherPositions(std::span<const std::int32_t> positions,
                                          std::span<const std::uint32_t> order)
{
    std::vector<std::int32_t> reordered(positions.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        std::copy_n(positions.data() + std::size_t(order[i]) * positionWidth, positionWidth,
                    reordered.data() + i * positionWidth);
    }
    return reordered;
}

std::size_t storedBytes(const std::vector<Chunk>& chunks)
{
    std::size_t bytes = 0;
    for (const auto& chunk : chunks) bytes += chunk.data.size() + 20;
    return bytes;
}

void writeChunks(Writer& writer, const std::vector<Chunk>& chunks)
{
    for (const auto& chunk : chunks) writer.write(chunk);
}

} // namespace

void writeGeoLayout(Writer& writer, const GeoLayout& layout, SecondaryCompression compression, const Check& check)
{
    writer.beginStream("", geometryLayoutStream);
    Bytes header;
    put(header, layout.polygonWidth);
    put(header, layout.positionStep);
    put(header, layout.uvWidth);
    put(header, layout.uvStep);
    writer.write(pack(ChunkKind::Metadata, 1, std::move(header), SecondaryCompression::None));
    writeChunks(writer, encode(ChunkKind::Connectivity, std::span(layout.cornerPoints), layout.polygonWidth,
                               false, compression, check));
    if (!layout.positions.empty()) {
        const auto positions = std::span(layout.positions);
        if (!layout.cornerPoints.empty()) {
            const auto order = firstUse(layout.cornerPoints, positions.size() / positionWidth);
            const auto reordered = gatherPositions(positions, order);
            writeChunks(writer, encode(ChunkKind::Positions, std::span(reordered), positionWidth,
                                       true, compression, check));
        } else {
            auto encoded = encode(ChunkKind::Positions, positions, positionWidth, true, compression, check);
            if (!layout.spatialOrder.empty()) {
                const auto reordered = gatherPositions(positions, layout.spatialOrder);
                auto spatial = encode(ChunkKind::Positions, std::span(reordered), positionWidth,
                                      true, compression, check);
                auto order = encode(ChunkKind::PointOrder, std::span(layout.spatialOrder), 1,
                                    true, compression, check);
                if (storedBytes(spatial) + storedBytes(order) < storedBytes(encoded)) {
                    writeChunks(writer, order);
                    encoded = std::move(spatial);
                }
            }
            writeChunks(writer, encoded);
        }
    }
    if (layout.uvWidth != 0) {
        writeChunks(writer, encode(ChunkKind::PointUV, std::span(layout.pointUV), layout.uvWidth,
                                   true, compression, check));
        writeChunks(writer, encode(ChunkKind::SeamCorners, std::span(layout.seamCorners), 1,
                                   true, compression, check));
        writeChunks(writer, encode(ChunkKind::SeamUV, std::span(layout.seamUV), layout.uvWidth,
                                   true, compression, check));
    }
}

GeoLayout readGeoLayout(Reader& reader, const Check& check)
{
    auto metadata = reader.read();
    requireLayout(metadata.kind == ChunkKind::Metadata && metadata.count == 1 && metadata.rawSize == 24);
    const auto bytes = unpack(std::move(metadata));
    std::span<const std::uint8_t> header(bytes);
    GeoLayout layout;
    layout.polygonWidth = get<std::uint32_t>(header);
    layout.positionStep = get<double>(header);
    layout.uvWidth = get<std::uint32_t>(header);
    layout.uvStep = get<double>(header);
    requireLayout(layout.polygonWidth > 0 && layout.polygonWidth <= valuesPerChunk &&
                  std::isfinite(layout.positionStep) && layout.positionStep >= 0 &&
                  layout.uvWidth <= 3 && std::isfinite(layout.uvStep) && layout.uvStep >= 0);
    auto previousKind = ChunkKind::Connectivity;
    while (reader.more()) {
        if (check) check();
        auto chunk = reader.read();
        const auto kind = chunk.kind;
        requireLayout(kind >= previousKind && kind <= ChunkKind::SeamUV);
        previousKind = kind;
        switch (kind) {
        case ChunkKind::Connectivity: decode(std::move(chunk), layout.cornerPoints, layout.polygonWidth, false); break;
        case ChunkKind::PointOrder: decode(std::move(chunk), layout.spatialOrder, 1, true); break;
        case ChunkKind::Positions: decode(std::move(chunk), layout.positions, positionWidth, true); break;
        case ChunkKind::PointUV: decode(std::move(chunk), layout.pointUV, layout.uvWidth, true); break;
        case ChunkKind::SeamCorners: decode(std::move(chunk), layout.seamCorners, 1, true); break;
        case ChunkKind::SeamUV: decode(std::move(chunk), layout.seamUV, layout.uvWidth, true); break;
        default: throw std::runtime_error("Unknown SmallCache experimental chunk type");
        }
    }
    requireLayout(!layout.empty() && (layout.positionStep > 0) == !layout.positions.empty() &&
        (layout.uvStep > 0) == (layout.uvWidth > 0) && (layout.uvWidth > 0) == !layout.pointUV.empty() &&
        (layout.pointUV.empty() ? layout.seamCorners.empty() && layout.seamUV.empty()
                               : !layout.cornerPoints.empty() &&
                                 layout.seamUV.size() / layout.uvWidth == layout.seamCorners.size()));
    if (!layout.spatialOrder.empty()) {
        const auto points = layout.positions.size() / positionWidth;
        requireLayout(layout.cornerPoints.empty() && layout.spatialOrder.size() == points);
        std::vector<std::uint8_t> seen(points);
        for (const auto point : layout.spatialOrder) {
            requireLayout(point < points && !seen[point]);
            seen[point] = 1;
        }
    } else if (!layout.cornerPoints.empty() && !layout.positions.empty()) {
        layout.spatialOrder = firstUse(layout.cornerPoints, layout.positions.size() / positionWidth);
    }
    if (!layout.spatialOrder.empty()) {
        std::vector<std::int32_t> restored(layout.positions.size());
        for (std::size_t i = 0; i < layout.spatialOrder.size(); ++i) {
            std::copy_n(layout.positions.data() + i * positionWidth, positionWidth,
                        restored.data() + std::size_t(layout.spatialOrder[i]) * positionWidth);
        }
        layout.positions = std::move(restored);
        layout.spatialOrder.clear();
    }
    return layout;
}

} // namespace smallcache
