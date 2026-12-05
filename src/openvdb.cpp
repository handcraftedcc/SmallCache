#include <fastvdb/openvdb.hpp>
#include "binary.hpp"
#include "container.hpp"
#include "timing.hpp"

#include <openvdb/io/io.h>
#include <tbb/parallel_for.h>
#include <tbb/task_group.h>
#include <algorithm>
#include <array>
#include <sstream>

namespace fastvdb {
namespace {

constexpr std::size_t leavesPerChunk = 256;
constexpr std::size_t tilesPerChunk = 8192;
constexpr std::size_t chunksPerBatch = 12;
using Mask = openvdb::FloatTree::LeafNodeType::NodeMaskType;
static_assert(std::endian::native == std::endian::little,
              "OpenVDB metadata serialization requires a little-endian host");

template<class Value> constexpr unsigned components = std::is_same_v<Value, float> ? 1 : 3;

template<class Value> float component(const Value& value, unsigned channel)
{
    if constexpr (components<Value> == 1) return value;
    else return value[channel];
}

template<class Value> void setComponent(Value& value, unsigned channel, float sample)
{
    if constexpr (components<Value> == 1) value = sample;
    else value[channel] = sample;
}

template<class Value> bool sameValue(const Value& a, const Value& b)
{
    for (unsigned c = 0; c < components<Value>; ++c) {
        if (!sameFloat(component(a, c), component(b, c))) return false;
    }
    return true;
}

template<class Value> void writeValue(Bytes& out, const Value& value)
{
    for (unsigned c = 0; c < components<Value>; ++c) put(out, component(value, c));
}

template<class Value> Value readValue(std::span<const std::uint8_t>& in)
{
    Value value;
    for (unsigned c = 0; c < components<Value>; ++c) setComponent(value, c, get<float>(in));
    return value;
}

void writeCoord(Bytes& out, const openvdb::Coord& coord)
{
    for (unsigned axis = 0; axis < 3; ++axis) put(out, std::int32_t(coord[axis]));
}

openvdb::Coord readCoord(std::span<const std::uint8_t>& in, unsigned dimension)
{
    const openvdb::Coord coord{get<std::int32_t>(in), get<std::int32_t>(in), get<std::int32_t>(in)};
    for (unsigned axis = 0; axis < 3; ++axis) {
        if (static_cast<unsigned>(coord[axis]) % dimension) {
            throw std::runtime_error("Misaligned FastVDB tree coordinate");
        }
    }
    return coord;
}

void writeMask(Bytes& out, const Mask& mask)
{
    for (unsigned i = 0; i < 8; ++i) put(out, mask.getWord<std::uint64_t>(i));
}

Mask readMask(std::span<const std::uint8_t>& in)
{
    Mask mask;
    for (unsigned i = 0; i < 8; ++i) mask.getWord<std::uint64_t>(i) = get<std::uint64_t>(in);
    return mask;
}

std::string_view metadataString(std::span<const std::uint8_t>& in)
{
    const auto value = take(in, get<std::uint32_t>(in));
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::size_t validateMetadata(std::span<const std::uint8_t> in)
{
    const auto total = in.size();
    const auto count = get<std::uint32_t>(in);
    if (count > in.size() / 12) throw std::runtime_error("Invalid FastVDB metadata count");
    for (unsigned i = 0; i < count; ++i) {
        if (metadataString(in).empty() || metadataString(in).empty()) {
            throw std::runtime_error("Invalid FastVDB metadata name or type");
        }
        take(in, get<std::uint32_t>(in));
    }
    const auto metadataBytes = total - in.size();
    const auto map = metadataString(in);
    if (map == "NonlinearFrustumMap") {
        take(in, 8 * sizeof(double)); // Bounding box, taper and depth.
        if (metadataString(in) == "NonlinearFrustumMap") {
            throw std::runtime_error("Invalid nested FastVDB frustum transform");
        }
    }
    return metadataBytes;
}

std::span<const std::uint16_t> activeIndices(const Mask& mask, std::span<std::uint16_t> indices)
{
    std::size_t count = 0;
    for (auto voxel = mask.beginOn(); voxel; ++voxel) indices[count++] = std::uint16_t(voxel.pos());
    return indices.first(count);
}

template<class Leaf>
void writeLeaf(Bytes& out, const Leaf& leaf, const typename Leaf::ValueType& background,
               const Quality& quality)
{
    using Value = typename Leaf::ValueType;
    static_assert(Leaf::SIZE == leafSize);
    writeCoord(out, leaf.origin());
    const auto& active = leaf.getValueMask();
    writeMask(out, active);
    const auto* values = leaf.buffer().data();
    Mask exceptions;
    for (auto voxel = active.beginOff(); voxel; ++voxel) {
        if (!sameValue(values[voxel.pos()], background)) exceptions.setOn(voxel.pos());
    }
    put(out, std::uint8_t(!exceptions.isOff()));
    if (!exceptions.isOff()) {
        writeMask(out, exceptions);
        for (auto voxel = exceptions.beginOn(); voxel; ++voxel) writeValue(out, values[voxel.pos()]);
    }
    if (usesSpatialCodec(quality)) {
        std::array<std::uint16_t, leafSize> positions;
        const auto indices = activeIndices(active, positions);
        for (unsigned c = 0; c < components<Value>; ++c) {
            SpatialBlock samples{};
            for (auto i : indices) samples[i] = component(values[i], c);
            encodeSpatialComponent(out, samples, indices, component(background, c), quality);
        }
        return;
    }
    for (unsigned c = 0; c < components<Value>; ++c) {
        std::array<float, leafSize> samples;
        std::size_t count = 0;
        for (auto voxel = active.beginOn(); voxel; ++voxel) {
            samples[count++] = component(values[voxel.pos()], c);
        }
        encodeComponent(out, std::span(samples).first(count), component(background, c), quality);
    }
}

template<class Leaf>
std::unique_ptr<Leaf> readLeaf(std::span<const std::uint8_t>& in,
                              const typename Leaf::ValueType& background, bool spatialModes)
{
    using Value = typename Leaf::ValueType;
    const auto coord = readCoord(in, Leaf::DIM);
    const Mask active = readMask(in);
    auto leaf = std::make_unique<Leaf>(coord, background, false);
    auto* values = leaf->buffer().data();
    const auto hasExceptions = get<std::uint8_t>(in);
    if (hasExceptions > 1) throw std::runtime_error("Invalid FastVDB inactive value flag");
    if (hasExceptions) {
        const Mask exceptions = readMask(in);
        for (auto voxel = exceptions.beginOn(); voxel; ++voxel) {
            if (active.isOn(voxel.pos())) throw std::runtime_error("Invalid FastVDB inactive mask");
            values[voxel.pos()] = readValue<Value>(in);
        }
    }
    for (unsigned c = 0; c < components<Value>; ++c) {
        std::array<float, leafSize> samples;
        if (spatialModes && !active.isOff() && !in.empty() && isSpatialMode(in.front())) {
            std::array<std::uint16_t, leafSize> positions;
            const auto indices = activeIndices(active, positions);
            decodeSpatialComponent(in, samples, indices, component(background, c));
            for (auto i : indices) setComponent(values[i], c, samples[i]);
            continue;
        }
        decodeComponent(in, std::span(samples).first(active.countOn()), component(background, c));
        std::size_t i = 0;
        for (auto voxel = active.beginOn(); voxel; ++voxel) {
            setComponent(values[voxel.pos()], c, samples[i++]);
        }
    }
    leaf->setValueMask(active);
    return leaf;
}

template<class Node, class Value, class Record>
void visitTiles(const Node& node, const Value& background, const Record& record)
{
    if constexpr (Node::LEVEL > 0) {
        const auto firstChild = node.cbeginChildOn();
        bool represented = bool(firstChild);
        for (auto tile = node.cbeginValueAll(); tile; ++tile) {
            const bool active = tile.isValueOn();
            if constexpr (Node::LEVEL != openvdb::FloatTree::RootNodeType::LEVEL) {
                if (!active && sameValue(*tile, background)) continue;
            }
            record(Node::LEVEL, tile.getCoord(), active, *tile);
            represented = true;
        }
        if constexpr (Node::LEVEL != openvdb::FloatTree::RootNodeType::LEVEL) {
            // Keep a terminal internal node even when all of its tiles are background.
            if (!represented) record(Node::LEVEL, node.origin(), false, background);
        }
        if constexpr (Node::LEVEL > 1) {
            for (auto child = firstChild; child; ++child) visitTiles(*child, background, record);
        }
    }
}

template<class Grid>
void writeGrid(Writer& writer, const Grid& grid, const std::string& name, const Quality& quality,
               SecondaryCompression secondary, const WorkCheck& check)
{
    using Value = typename Grid::ValueType;
    using Leaf = typename Grid::TreeType::LeafNodeType;
    const auto& tree = grid.tree();
    const auto background = tree.background();
    writer.beginStream(name, components<Value>);
    std::ostringstream metadata(std::ios::binary);
    metadata.exceptions(std::ios::badbit | std::ios::failbit);
    grid.writeMeta(metadata);
    grid.writeTransform(metadata);
    const auto serialized = std::move(metadata).str();
    Bytes gridData;
    put(gridData, openvdb::OPENVDB_FILE_VERSION);
    put(gridData, std::uint32_t{OPENVDB_LIBRARY_MAJOR_VERSION_NUMBER});
    put(gridData, std::uint32_t{OPENVDB_LIBRARY_MINOR_VERSION_NUMBER});
    writeValue(gridData, background);
    gridData.insert(gridData.end(), serialized.begin(), serialized.end());
    writer.write(pack(ChunkKind::Metadata, 1, std::move(gridData), secondary));

    Bytes tiles;
    std::uint32_t tileCount = 0;
    const auto flushTiles = [&] {
        if (!tileCount) return;
        if (check) check();
        writer.write(pack(ChunkKind::Tiles, tileCount, std::move(tiles), secondary));
        tiles.clear();
        tileCount = 0;
    };
    visitTiles(tree.root(), background, [&](unsigned level, const openvdb::Coord& coord,
                                            bool active, const Value& value) {
        put(tiles, std::uint8_t(level | (active ? 4 : 0)));
        writeCoord(tiles, coord);
        writeValue(tiles, value);
        if (++tileCount == tilesPerChunk) flushTiles();
    });
    flushTiles();

    auto leaf = tree.cbeginLeaf();
    while (leaf) {
        if (check) check();
        std::array<const Leaf*, leavesPerChunk * chunksPerBatch> batch;
        std::size_t count = 0;
        for (; leaf && count < batch.size(); ++leaf) batch[count++] = &*leaf;
        const auto chunks = (count + leavesPerChunk - 1) / leavesPerChunk;
        std::array<Chunk, chunksPerBatch> encoded{};
        tbb::parallel_for(std::size_t{0}, chunks, [&](std::size_t i) {
            const auto first = i * leavesPerChunk;
            const auto end = std::min(first + leavesPerChunk, count);
            Bytes data;
            data.reserve((end - first) * (77 + 512 * components<Value>));
            for (auto j = first; j < end; ++j) writeLeaf(data, *batch[j], background, quality);
            encoded[i] = pack(ChunkKind::Leaves, std::uint32_t(end - first), std::move(data), secondary);
        });
        for (std::size_t i = 0; i < chunks; ++i) writer.write(encoded[i]);
    }
}

template<class Grid>
typename Grid::Ptr readGrid(Reader& reader, const StreamEntry& entry, const WorkCheck& check,
                            ReadProfile* profile)
{
    using Value = typename Grid::ValueType;
    using Leaf = typename Grid::TreeType::LeafNodeType;
    reader.beginStream(entry);
    auto metaChunk = reader.read(profile);
    if (metaChunk.kind != ChunkKind::Metadata || metaChunk.count != 1) {
        throw std::runtime_error("Missing FastVDB grid metadata");
    }
    const auto metaBytes = unpack(std::move(metaChunk), profile ? &profile->checksumWorkers : nullptr);
    std::span<const std::uint8_t> meta(metaBytes);
    const auto version = get<std::uint32_t>(meta);
    const auto major = get<std::uint32_t>(meta);
    const auto minor = get<std::uint32_t>(meta);
    if (version < openvdb::OPENVDB_FILE_VERSION_NEW_TRANSFORM || version > openvdb::OPENVDB_FILE_VERSION) {
        throw std::runtime_error("Unsupported OpenVDB metadata version in FastVDB grid");
    }
    const auto background = readValue<Value>(meta);
    const auto metadataBytes = validateMetadata(meta);
    auto grid = Grid::create(background);
    std::istringstream metadata(std::string(meta.begin(), meta.end()), std::ios::binary);
    metadata.exceptions(std::ios::badbit | std::ios::failbit);
    openvdb::io::setVersion(metadata, openvdb::VersionId{major, minor}, version);
    grid->readMeta(metadata);
    if (static_cast<std::size_t>(metadata.tellg()) != metadataBytes) {
        throw std::runtime_error("Invalid FastVDB metadata length");
    }
    grid->readTransform(metadata);
    if (static_cast<std::size_t>(metadata.tellg()) != meta.size()) {
        throw std::runtime_error("Invalid FastVDB transform length");
    }
    grid->setName(entry.name);

    auto accessor = grid->getAccessor();
    const bool spatialModes = reader.hasSpatialModes();
    std::vector<Chunk> batch;
    batch.reserve(chunksPerBatch);
    const auto isLeaves = [](const Chunk& chunk) {
        return chunk.kind == ChunkKind::Leaves && chunk.count <= leavesPerChunk &&
               chunk.rawSize >= chunk.count * 77;
    };
    while (reader.more()) {
        if (check) check();
        auto chunk = reader.read(profile);
        if (isLeaves(chunk)) {
            batch.push_back(std::move(chunk));
            break;
        }
        if (chunk.kind != ChunkKind::Tiles || chunk.count > tilesPerChunk ||
            chunk.rawSize != chunk.count * (13 + 4 * components<Value>)) {
            throw std::runtime_error("Invalid FastVDB grid chunk");
        }
        const auto count = chunk.count;
        const auto data = unpack(std::move(chunk), profile ? &profile->checksumWorkers : nullptr);
        std::span<const std::uint8_t> in(data);
        constexpr std::array tileDimensions = {0u, 8u, 128u, 4096u};
        for (unsigned i = 0; i < count; ++i) {
            const auto flags = get<std::uint8_t>(in);
            const unsigned level = flags & 3;
            if (flags > 7 || !level) throw std::runtime_error("Invalid FastVDB tile level");
            const auto coord = readCoord(in, tileDimensions[level]);
            const auto value = readValue<Value>(in);
            accessor.addTile(level, coord, value, bool(flags & 4));
        }
    }

    const auto fill = [&](std::vector<Chunk>& target) {
        while (reader.more() && target.size() < chunksPerBatch) {
            auto chunk = reader.read(profile);
            if (!isLeaves(chunk)) throw std::runtime_error("Invalid FastVDB leaf chunk");
            target.push_back(std::move(chunk));
        }
    };
    std::vector<Chunk> next;
    next.reserve(chunksPerBatch);
    if (!batch.empty()) fill(batch);
    while (!batch.empty()) {
        if (check) check();
        std::array<std::vector<std::unique_ptr<Leaf>>, chunksPerBatch> decoded;
        std::array<ReadProfile::Duration, chunksPerBatch> checksumTime{}, unpackTime{}, decodeTime{};
        tbb::task_group workers;
        workers.run([&] {
            const StageTimer parallel(profile ? &profile->parallelLeaves : nullptr);
            tbb::parallel_for(std::size_t{0}, batch.size(), [&](std::size_t i) {
                const auto count = batch[i].count;
                const auto data = unpack(std::move(batch[i]), profile ? &checksumTime[i] : nullptr,
                                         profile ? &unpackTime[i] : nullptr);
                const StageTimer timer(profile ? &decodeTime[i] : nullptr);
                std::span<const std::uint8_t> in(data);
                decoded[i].reserve(count);
                for (unsigned j = 0; j < count; ++j) {
                    decoded[i].push_back(readLeaf<Leaf>(in, background, spatialModes));
                }
                if (!in.empty()) throw std::runtime_error("Trailing data in FastVDB leaf chunk");
            });
        });
        try {
            fill(next);
        } catch (...) {
            workers.cancel();
            try { workers.wait(); } catch (...) {}
            throw;
        }
        workers.wait();
        if (profile) {
            for (std::size_t i = 0; i < batch.size(); ++i) {
                profile->checksumWorkers += checksumTime[i];
                profile->leafDecompressWorkers += unpackTime[i];
                profile->leafDecodeWorkers += decodeTime[i];
            }
        }
        const StageTimer insertion(profile ? &profile->treeInsertion : nullptr);
        for (auto& leaves : decoded) {
            for (auto& leaf : leaves) {
                if (accessor.probeLeaf(leaf->origin())) throw std::runtime_error("Duplicate FastVDB leaf");
                accessor.addLeaf(leaf.release());
            }
        }
        batch.clear();
        batch.swap(next);
    }
    return grid;
}

} // namespace

void writeVDB(const std::filesystem::path& path, std::span<const GridInput> grids,
              const EncodeSettings& settings)
{
    if (grids.empty()) throw std::runtime_error("No VDB grids matched");
    validateQuality(settings.quality);
    std::vector<Quality> qualities;
    qualities.reserve(grids.size());
    for (const auto& input : grids) {
        if (settings.check) settings.check();
        if (!input.grid || (!input.grid->isType<openvdb::FloatGrid>() &&
                            !input.grid->isType<openvdb::Vec3SGrid>())) {
            throw std::runtime_error("Unsupported FastVDB grid type for '" + input.name +
                                     "' (expected FloatGrid or Vec3fGrid)");
        }
        auto quality = settings.gridQuality ? settings.gridQuality(input.name) : settings.quality;
        validateQuality(quality);
        // Preserve signed distance fields exactly until a sign-aware codec is available.
        if (input.grid->getGridClass() == openvdb::GRID_LEVEL_SET) quality.precision = Precision::Raw;
        qualities.push_back(quality);
    }
    const auto secondary = settings.secondaryCompression.value_or(
        settings.useLZ4 ? SecondaryCompression::LZ4 : SecondaryCompression::None);
    const auto minorVersion = secondary == SecondaryCompression::Zstandard
        ? zstandardMinorVersion : std::uint16_t(std::ranges::any_of(qualities, usesSpatialCodec));
    Writer writer(path, minorVersion);
    for (std::size_t i = 0; i < grids.size(); ++i) {
        if (settings.check) settings.check();
        const auto& input = grids[i];
        const auto& quality = qualities[i];
        if (const auto scalar = openvdb::gridConstPtrCast<openvdb::FloatGrid>(input.grid)) {
            writeGrid(writer, *scalar, input.name, quality, secondary, settings.check);
        } else {
            const auto vector = openvdb::gridConstPtrCast<openvdb::Vec3SGrid>(input.grid);
            writeGrid(writer, *vector, input.name, quality, secondary, settings.check);
        }
    }
    if (settings.check) settings.check();
    writer.finish();
}

openvdb::GridPtrVec readVDB(const std::filesystem::path& path, const GridFilter& filter,
                           const WorkCheck& check, ReadProfile* profile)
{
    Reader reader(path);
    openvdb::GridPtrVec grids;
    for (const auto& entry : reader.streams()) {
        if (filter && !filter(entry.name)) continue;
        if (check) check();
        if (entry.components == 1) grids.push_back(readGrid<openvdb::FloatGrid>(reader, entry, check, profile));
        else grids.push_back(readGrid<openvdb::Vec3SGrid>(reader, entry, check, profile));
    }
    return grids;
}

std::vector<GridInfo> info(const std::filesystem::path& path)
{
    const Reader reader(path);
    std::vector<GridInfo> grids;
    for (const auto& entry : reader.streams()) {
        grids.push_back({entry.name, entry.components, entry.end - entry.begin});
    }
    return grids;
}

} // namespace fastvdb
