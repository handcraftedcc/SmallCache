#include <smallcache/geometry.hpp>

#include "binary.hpp"
#include "container.hpp"
#include "geometry_layout.hpp"

#include <tbb/parallel_for.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <ostream>
#include <set>
#include <stdexcept>

namespace smallcache {
namespace {

using fastvdb::Bytes;
using fastvdb::ChunkKind;
using fastvdb::ContainerKind;
using fastvdb::Reader;
using fastvdb::SecondaryCompression;
using fastvdb::Writer;
using fastvdb::get;
using fastvdb::put;
using fastvdb::take;

constexpr std::size_t blockElements = 512;
constexpr std::size_t nativeChunkBytes = 2 * 1024 * 1024;
constexpr std::size_t vertexOrderChunkElements = 65536;
constexpr std::uint8_t vertexOrderStream = 5;
constexpr std::uint32_t maxTupleSize = 4096;
constexpr std::uint8_t rawMode = 32;

std::size_t elementsPerChunk(std::uint32_t tupleSize)
{
    const auto maxBlocks = (1024 * 1024) / (blockElements * sizeof(float) * tupleSize);
    return blockElements * std::clamp(maxBlocks, std::size_t{1}, std::size_t{16});
}

float reconstruct(float minimum, double range, std::uint32_t code, std::uint32_t levels)
{
    return float(double(minimum) + (double(code) / levels) * range);
}

void encodeComponent(Bytes& out, std::span<const float> samples, FloatError error)
{
    const auto first = samples.front();
    if (std::ranges::all_of(samples, [first](float x) { return fastvdb::sameFloat(x, first); })) {
        put(out, std::uint8_t{0});
        put(out, first);
        return;
    }
    if ((error.absolute > 0 || error.relative > 0) && std::ranges::all_of(samples, [](float value) {
            const auto bits = std::bit_cast<std::uint32_t>(value);
            const auto magnitude = bits & 0x7fffffffu;
            return bits == 0 || (magnitude >= 0x00800000u && magnitude < 0x7f800000u);
        })) {
        const auto [minimum, maximum] = std::ranges::minmax(samples);
        const double range = double(maximum) - minimum;
        const auto errorLimit = [error](double value) {
            return std::max(error.absolute, error.relative * std::abs(value));
        };
        const auto largestLimit = std::max(errorLimit(minimum), errorLimit(maximum));
        std::array<std::uint32_t, blockElements> codes;
        for (const std::uint8_t bits : {4, 8, 12, 16, 24}) {
            const auto levels = (1u << bits) - 1;
            if (range / (2 * levels) > largestLimit ||
                8 + (samples.size() * bits + 7) / 8 >= samples.size_bytes()) {
                continue;
            }
            bool withinTolerance = true;
            for (std::size_t i = 0; i < samples.size(); ++i) {
                const double original = samples[i];
                codes[i] = std::uint32_t(std::round(((original - minimum) / range) * levels));
                const double restored = reconstruct(minimum, range, codes[i], levels);
                if (std::abs(restored - original) > errorLimit(original)) {
                    withinTolerance = false;
                    break;
                }
            }
            if (!withinTolerance) continue;
            put(out, bits);
            put(out, minimum);
            put(out, maximum);
            std::uint32_t pending = 0;
            unsigned count = 0;
            for (const auto code : std::span(codes).first(samples.size())) {
                pending |= code << count;
                count += bits;
                while (count >= 8) {
                    put(out, static_cast<std::uint8_t>(pending));
                    pending >>= 8;
                    count -= 8;
                }
            }
            if (count) put(out, static_cast<std::uint8_t>(pending));
            return;
        }
    }
    put(out, rawMode);
    // Separate the byte planes of the raw float bits for lossless compression.
    for (unsigned shift = 0; shift < 32; shift += 8) {
        for (float sample : samples) {
            put(out, static_cast<std::uint8_t>(std::bit_cast<std::uint32_t>(sample) >> shift));
        }
    }
}

void decodeComponent(std::span<const std::uint8_t>& in, float* samples, std::size_t count, std::size_t stride)
{
    const auto mode = get<std::uint8_t>(in);
    if (mode == 0) {
        const auto value = get<float>(in);
        for (std::size_t i = 0; i < count; ++i) samples[i * stride] = value;
    } else if (mode == rawMode) {
        const auto planes = take(in, count * sizeof(float));
        for (std::size_t i = 0; i < count; ++i) {
            const auto bits = std::uint32_t(planes[i]) | (std::uint32_t(planes[i + count]) << 8) |
                (std::uint32_t(planes[i + 2 * count]) << 16) | (std::uint32_t(planes[i + 3 * count]) << 24);
            samples[i * stride] = std::bit_cast<float>(bits);
        }
    } else {
        if (mode != 4 && mode != 8 && mode != 12 && mode != 16 && mode != 24) {
            throw std::runtime_error("Invalid SmallCache Geo float block encoding");
        }
        const auto minimum = get<float>(in);
        const auto maximum = get<float>(in);
        if (!std::isfinite(minimum) || !std::isfinite(maximum) || maximum <= minimum) {
            throw std::runtime_error("Invalid SmallCache Geo quantization range");
        }
        const auto range = double(maximum) - minimum;
        const auto levels = (1u << mode) - 1;
        auto packed = take(in, (count * mode + 7) / 8);
        std::uint32_t pending = 0;
        unsigned available = 0;
        for (std::size_t i = 0; i < count; ++i) {
            while (available < mode) {
                pending |= std::uint32_t(get<std::uint8_t>(packed)) << available;
                available += 8;
            }
            samples[i * stride] = reconstruct(minimum, range, pending & levels, levels);
            pending >>= mode;
            available -= mode;
        }
        if (pending) throw std::runtime_error("Invalid SmallCache Geo float block padding");
    }
}

std::size_t blocksFor(std::size_t count)
{
    return (count + blockElements - 1) / blockElements;
}

void writeFloatChunk(Writer& writer, const FloatSource& source, std::uint64_t offset,
                     std::uint32_t count, SecondaryCompression compression)
{
    const auto width = source.attribute.tupleSize;
    std::vector<float> samples(std::size_t(count) * width);
    source.read(offset, samples);
    std::vector<Bytes> blocks(blocksFor(count));
    tbb::parallel_for(std::size_t{0}, blocks.size(), [&](std::size_t block) {
        auto& data = blocks[block];
        const auto begin = block * blockElements;
        const auto size = std::min(blockElements, count - begin);
        data.reserve((size * sizeof(float) + 1) * width);
        std::array<float, blockElements> component;
        for (std::size_t c = 0; c < width; ++c) {
            for (std::size_t i = 0; i < size; ++i) component[i] = samples[(begin + i) * width + c];
            encodeComponent(data, std::span(component).first(size), source.error);
        }
    });
    Bytes chunk;
    for (const auto& block : blocks) {
        put(chunk, static_cast<std::uint32_t>(block.size()));
        chunk.insert(chunk.end(), block.begin(), block.end());
    }
    writer.write(pack(ChunkKind::FloatTuples, count, std::move(chunk), compression));
}

std::vector<float> readFloatChunk(std::span<const std::uint8_t> data, std::uint32_t count,
                                  std::uint32_t width)
{
    std::vector<std::span<const std::uint8_t>> blocks(blocksFor(count));
    for (auto& block : blocks) {
        const auto bytes = get<std::uint32_t>(data);
        block = take(data, bytes);
    }
    if (!data.empty()) throw std::runtime_error("Trailing data in SmallCache Geo attribute chunk");
    std::vector<float> samples(std::size_t(count) * width);
    tbb::parallel_for(std::size_t{0}, blocks.size(), [&](std::size_t block) {
        auto data = blocks[block];
        const auto begin = block * blockElements;
        const auto size = std::min(blockElements, count - begin);
        auto* output = samples.data() + begin * width;
        for (std::size_t c = 0; c < width; ++c) decodeComponent(data, output + c, size, width);
        if (!data.empty()) throw std::runtime_error("Trailing data in SmallCache Geo float block");
    });
    return samples;
}

class NativeOutput final : public std::streambuf {
public:
    NativeOutput(Writer& writer, SecondaryCompression compression, const Check& check)
        : writer(writer), compression(compression), check(check), buffer(nativeChunkBytes)
    {
        reset();
    }

    void finish()
    {
        if (pptr() == pbase()) return;
        if (check) check();
        const auto size = static_cast<std::uint32_t>(pptr() - pbase());
        writer.write(pack(ChunkKind::Native, size, Bytes(pbase(), pptr()), compression));
        written = true;
        reset();
    }

    bool hasData() const { return written; }

protected:
    int_type overflow(int_type value) override
    {
        finish();
        if (!traits_type::eq_int_type(value, traits_type::eof())) {
            *pptr() = traits_type::to_char_type(value);
            pbump(1);
        }
        return traits_type::not_eof(value);
    }

private:
    void reset() { setp(buffer.data(), buffer.data() + buffer.size()); }

    Writer& writer;
    SecondaryCompression compression;
    const Check& check;
    std::vector<char> buffer;
    bool written = false;
};

bool validAttribute(const FloatAttribute& attribute)
{
    return attribute.owner >= AttributeOwner::Point && attribute.owner <= AttributeOwner::Detail &&
        !attribute.name.empty() && attribute.name.find('\0') == std::string::npos &&
        attribute.elements > 0 && attribute.tupleSize > 0 && attribute.tupleSize <= maxTupleSize;
}

} // namespace

bool FloatError::isValid() const
{
    return std::isfinite(absolute) && absolute >= 0 && std::isfinite(relative) &&
        relative >= 0 && relative <= 1;
}

GeoSettings geoSettings(GeoPreset preset)
{
    switch (preset) {
    case GeoPreset::Lossless: return {};
    case GeoPreset::Fast: return {0.001, 0.001, SecondaryCompression::LZ4};
    case GeoPreset::Production: return {0.0001, 0.0001, SecondaryCompression::LZ4};
    case GeoPreset::Balanced: return {0.001, 0.001, SecondaryCompression::Zstandard};
    case GeoPreset::Compact: return {0.005, 0.005, SecondaryCompression::Zstandard};
    case GeoPreset::Preview: return {0.025, 0.025, SecondaryCompression::LZ4};
    case GeoPreset::Custom: return geoSettings(GeoPreset::Production);
    }
    throw std::invalid_argument("Invalid SmallCache Geo preset");
}

void writeGeometry(const std::filesystem::path& path, const GeoSettings& settings,
                   std::span<const FloatSource> attributes, const NativeSource& native,
                   std::span<const std::uint64_t> vertexOrder, const Check& check, const GeoLayout& layout)
{
    Writer writer(path, layout.empty() ? 0 : fastvdb::geometryLayoutMinorVersion, ContainerKind::Geometry);
    std::set<std::pair<AttributeOwner, std::string>> seen;
    for (const auto& source : attributes) {
        const auto& attr = source.attribute;
        if (!validAttribute(attr) || !source.error.isValid() || !seen.emplace(attr.owner, attr.name).second) {
            throw std::runtime_error("Invalid SmallCache Geo attribute stream");
        }
        const auto owner = static_cast<std::uint8_t>(attr.owner);
        writer.beginStream(attr.name, owner);
        Bytes descriptor;
        put(descriptor, owner);
        put(descriptor, attr.tupleSize);
        put(descriptor, attr.elements);
        descriptor.insert(descriptor.end(), attr.name.begin(), attr.name.end());
        writer.write(pack(ChunkKind::Metadata, 1, std::move(descriptor), SecondaryCompression::None));
        const auto perChunk = elementsPerChunk(attr.tupleSize);
        for (std::uint64_t offset = 0; offset < attr.elements;) {
            if (check) check();
            const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(perChunk, attr.elements - offset));
            writeFloatChunk(writer, source, offset, count, settings.compression);
            offset += count;
        }
    }
    if (!layout.empty()) writeGeoLayout(writer, layout, settings.compression, check);
    if (!vertexOrder.empty()) {
        writer.beginStream("", vertexOrderStream);
        while (!vertexOrder.empty()) {
            if (check) check();
            const auto count = std::min(vertexOrder.size(), vertexOrderChunkElements);
            Bytes data;
            data.reserve(count * sizeof(std::uint64_t));
            for (const auto index : vertexOrder.first(count)) put(data, index);
            writer.write(pack(ChunkKind::VertexOrder, static_cast<std::uint32_t>(count),
                              std::move(data), settings.compression));
            vertexOrder = vertexOrder.subspan(count);
        }
    }
    writer.beginStream("", 0);
    NativeOutput buffer(writer, settings.compression, check);
    std::ostream output(&buffer);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    native(output);
    buffer.finish();
    if (!buffer.hasData()) throw std::runtime_error("Missing SmallCache Geo native geometry");
    if (check) check();
    writer.finish();
}

void readGeometry(const std::filesystem::path& path, const NativeSink& native,
                  const AttributeSink& attribute, const VertexOrderSink& vertexOrder, const Check& check,
                  const GeoLayoutSink& layout)
{
    Reader reader(path, ContainerKind::Geometry);
    const auto& entries = reader.streams();
    if (entries.back().components != 0) throw std::runtime_error("Missing SmallCache Geo native geometry");
    {
        reader.beginStream(entries.back());
        Bytes payload;
        while (reader.more()) {
            if (check) check();
            auto chunk = reader.read();
            if (chunk.kind != ChunkKind::Native || chunk.rawSize > nativeChunkBytes || chunk.count != chunk.rawSize) {
                throw std::runtime_error("Invalid SmallCache Geo native chunk");
            }
            auto bytes = unpack(std::move(chunk));
            payload.insert(payload.end(), bytes.begin(), bytes.end());
        }
        native(payload);
    }
    auto streams = std::span(entries).first(entries.size() - 1);
    if (!streams.empty() && streams.back().components == vertexOrderStream) {
        if (!vertexOrder) throw std::runtime_error("SmallCache Geo requires a vertex order decoder");
        reader.beginStream(streams.back());
        std::vector<std::uint64_t> order;
        while (reader.more()) {
            if (check) check();
            auto chunk = reader.read();
            if (chunk.kind != ChunkKind::VertexOrder || chunk.count > vertexOrderChunkElements ||
                chunk.rawSize != chunk.count * sizeof(std::uint64_t)) {
                throw std::runtime_error("Invalid SmallCache Geo vertex order chunk");
            }
            const auto data = unpack(std::move(chunk));
            std::span<const std::uint8_t> remaining(data);
            while (!remaining.empty()) order.push_back(get<std::uint64_t>(remaining));
        }
        vertexOrder(order);
        streams = streams.first(streams.size() - 1);
    }
    if (!streams.empty() && streams.back().components == fastvdb::geometryLayoutStream) {
        if (!layout) throw std::runtime_error("SmallCache Geo requires an experimental geometry decoder");
        reader.beginStream(streams.back());
        layout(readGeoLayout(reader, check));
        streams = streams.first(streams.size() - 1);
    }
    std::set<std::pair<AttributeOwner, std::string>> seen;
    for (const auto& entry : streams) {
        if (check) check();
        reader.beginStream(entry);
        auto metadata = reader.read();
        if (metadata.kind != ChunkKind::Metadata || metadata.count != 1 ||
            metadata.rawSize != 13 + entry.name.size()) {
            throw std::runtime_error("Invalid SmallCache Geo attribute descriptor");
        }
        const auto descriptor = unpack(std::move(metadata));
        std::span<const std::uint8_t> data(descriptor);
        FloatAttribute attr{static_cast<AttributeOwner>(get<std::uint8_t>(data)), entry.name,
                            get<std::uint32_t>(data), get<std::uint64_t>(data)};
        if (static_cast<std::uint8_t>(attr.owner) != entry.components || !validAttribute(attr) ||
            !std::ranges::equal(data, entry.name, {}, [](std::uint8_t byte) { return static_cast<char>(byte); }) ||
            !seen.emplace(attr.owner, attr.name).second) {
            throw std::runtime_error("Invalid SmallCache Geo attribute descriptor");
        }
        const auto sink = attribute(attr);
        const auto perChunk = elementsPerChunk(attr.tupleSize);
        std::uint64_t offset = 0;
        while (reader.more()) {
            if (check) check();
            auto chunk = reader.read();
            const auto count = chunk.count;
            if (chunk.kind != ChunkKind::FloatTuples || count != std::min<std::uint64_t>(perChunk, attr.elements - offset)) {
                throw std::runtime_error("Invalid SmallCache Geo attribute chunk");
            }
            const auto samples = readFloatChunk(unpack(std::move(chunk)), count, attr.tupleSize);
            sink(offset, samples);
            offset += count;
        }
        if (offset != attr.elements) throw std::runtime_error("Incomplete SmallCache Geo attribute stream");
    }
}

std::vector<GeoStreamInfo> geometryInfo(const std::filesystem::path& path)
{
    const Reader reader(path, ContainerKind::Geometry);
    std::vector<GeoStreamInfo> streams;
    for (const auto& entry : reader.streams()) {
        if (entry.components == fastvdb::geometryLayoutStream) {
            streams.push_back({"Experimental geometry", entry.end - entry.begin, {}});
            continue;
        }
        if (entry.components == vertexOrderStream) {
            streams.push_back({"Vertex order", entry.end - entry.begin, {}});
            continue;
        }
        std::optional<AttributeOwner> owner;
        if (entry.components) owner = static_cast<AttributeOwner>(entry.components);
        streams.push_back({entry.name, entry.end - entry.begin, owner});
    }
    return streams;
}

} // namespace smallcache
