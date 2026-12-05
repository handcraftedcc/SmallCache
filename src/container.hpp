#pragma once

#include <fastvdb/codec.hpp>
#include <fastvdb/read_profile.hpp>
#include <filesystem>
#include <fstream>
#include <string>

namespace fastvdb {

enum class ContainerKind : std::uint8_t { VDB, Geometry };
enum class ChunkKind : std::uint8_t {
    Metadata = 1, Tiles = 2, Leaves = 3, Native = 4, FloatTuples = 5, VertexOrder = 6,
    Connectivity = 7, PointOrder = 8, Positions = 9, PointUV = 10, SeamCorners = 11, SeamUV = 12
};
constexpr std::uint16_t zstandardMinorVersion = 2;
constexpr std::uint16_t geometryLayoutMinorVersion = 1;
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
    explicit Writer(const std::filesystem::path& path, std::uint16_t minorVersion = 0,
                    ContainerKind kind = ContainerKind::VDB);
    ~Writer();
    void beginStream(std::string name, std::uint8_t components);
    void write(const Chunk& chunk);
    void finish();

private:
    std::filesystem::path destination, scratch, temporary;
    std::ofstream stream;
    std::vector<StreamEntry> entries;
    std::uint16_t minorVersion;
    ContainerKind kind;
};

class Reader {
public:
    explicit Reader(const std::filesystem::path& path, ContainerKind kind = ContainerKind::VDB);
    const std::vector<StreamEntry>& streams() const { return entries; }
    bool hasSpatialModes() const { return minorVersion >= 1; }
    void beginStream(const StreamEntry& entry);
    bool more() const { return remaining != 0; }
    Chunk read(ReadProfile* profile = nullptr);

private:
    std::ifstream stream;
    std::vector<StreamEntry> entries;
    std::uint64_t remaining = 0;
    std::uint16_t minorVersion = 0;
    ContainerKind kind;
};

} // namespace fastvdb
