#pragma once

#include <smallcache/codec.hpp>
#include <smallcache/read_profile.hpp>
#include <filesystem>
#include <fstream>
#include <string>

namespace smallcache {

enum class ContainerKind : std::uint8_t { VDB, Geometry };
enum class ChunkKind : std::uint8_t {
    Metadata = 1, Tiles = 2, Leaves = 3, Native = 4, FloatTuples = 5, VertexOrder = 6,
    PointOrder = 8, Positions = 9, PointUV = 10, SeamCorners = 11, SeamUV = 12,
    // Kinds 8-19 belong to the predictive layout stream (geometry_layout.cpp); kinds 20-29
    // belong to numeric attribute streams (geometry.cpp). Add new kinds in these ranges.
    ConnectivityDelta = 13, PolygonSizes = 14, TopologyStart = 15, TopologySymbols = 16,
    TopologyExplicit = 17, TopologyNewPoints = 18,
    IntTuples = 20,
};
// Both containers are format version 1.0.
constexpr std::uint16_t formatMajorVersion = 1;
constexpr std::uint16_t formatMinorVersion = 0;
constexpr std::uint8_t geometryLayoutStream = 6;

struct Chunk {
    ChunkKind kind;
    SecondaryCompression codec = SecondaryCompression::None;
    std::uint32_t count = 0;
    std::uint32_t rawSize = 0;
    Bytes data;
    std::uint32_t checksumSeed = 0;
    std::uint32_t expectedChecksum = 0;
};

struct StreamEntry {
    std::string name;
    std::uint8_t components;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

Chunk pack(ChunkKind kind, std::uint32_t count, Bytes data, SecondaryCompression secondary,
           unsigned shuffleWidth = 0);
Bytes unpack(Chunk chunk, ReadProfile::Duration* checksumTime = nullptr,
             ReadProfile::Duration* decompressTime = nullptr);

class Writer {
public:
    explicit Writer(const std::filesystem::path& path, ContainerKind kind = ContainerKind::VDB);
    ~Writer();
    void beginStream(std::string name, std::uint8_t components);
    void write(const Chunk& chunk);
    void finish();

private:
    std::filesystem::path destination, scratch, temporary;
    std::ofstream stream;
    std::vector<StreamEntry> entries;
    ContainerKind kind;
};

class Reader {
public:
    explicit Reader(const std::filesystem::path& path, ContainerKind kind = ContainerKind::VDB);
    const std::vector<StreamEntry>& streams() const { return entries; }
    void beginStream(const StreamEntry& entry);
    bool more() const { return remaining != 0; }
    Chunk read(ReadProfile* profile = nullptr);

private:
    std::ifstream stream;
    std::vector<StreamEntry> entries;
    std::uint64_t remaining = 0;
    ContainerKind kind;
};

} // namespace smallcache
