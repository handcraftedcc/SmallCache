#include "container.hpp"
#include "binary.hpp"
#include "checksum.hpp"
#include "timing.hpp"

#include <blosc.h>
#include <chrono>
#include <random>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fastvdb {
namespace {

constexpr std::uint32_t magic(ContainerKind kind)
{
    return kind == ContainerKind::VDB ? 0x42445646 : 0x45474353; // FVDB / SCGE
}
constexpr std::size_t headerSize = 32;
constexpr std::size_t chunkHeaderSize = 20;
constexpr std::uint32_t chunkLimit = 16 * 1024 * 1024;
constexpr std::uint32_t gridLimit = 65536;
constexpr std::uint32_t nameLimit = 4096;

void writeBytes(std::ostream& stream, const Bytes& data)
{
    stream.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

Bytes readBytes(std::istream& stream, std::size_t count)
{
    Bytes data(count);
    stream.read(reinterpret_cast<char*>(data.data()), std::streamsize(count));
    if (!stream) throw std::runtime_error("Truncated SmallCache file");
    return data;
}

void cleanup(const std::filesystem::path& temporary, const std::filesystem::path& scratch)
{
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    std::filesystem::remove(scratch, ignored);
}

} // namespace

Chunk pack(ChunkKind kind, std::uint32_t count, Bytes data, SecondaryCompression secondary,
           unsigned shuffleWidth)
{
    if (data.empty() || data.size() > chunkLimit) throw std::runtime_error("Invalid FastVDB chunk size");
    Chunk chunk{kind, SecondaryCompression::None, count, static_cast<std::uint32_t>(data.size()), {}};
    const char* compressor = nullptr;
    switch (secondary) {
    case SecondaryCompression::None: break;
    case SecondaryCompression::LZ4: compressor = BLOSC_LZ4_COMPNAME; break;
    case SecondaryCompression::Zstandard: compressor = BLOSC_ZSTD_COMPNAME; break;
    default: throw std::runtime_error("Invalid FastVDB secondary compression");
    }
    if (compressor) {
        if (secondary == SecondaryCompression::Zstandard && blosc_compname_to_compcode(compressor) < 0) {
            throw std::runtime_error("This C-Blosc build does not support Zstandard");
        }
        chunk.data.resize(data.size());
        const int size = blosc_compress_ctx(shuffleWidth ? 5 : 1,
                                            shuffleWidth ? BLOSC_BITSHUFFLE : BLOSC_NOSHUFFLE,
                                            shuffleWidth ? shuffleWidth : 1, data.size(), data.data(),
                                            chunk.data.data(), chunk.data.size(), compressor, 0, 1);
        if (size < 0 && secondary == SecondaryCompression::Zstandard) {
            throw std::runtime_error("Could not compress FastVDB chunk with Zstandard");
        }
        if (size > 0 && static_cast<std::size_t>(size) < data.size()) {
            chunk.codec = secondary;
            chunk.data.resize(size);
            return chunk;
        }
    }
    chunk.data = std::move(data);
    return chunk;
}

Bytes unpack(Chunk chunk, ReadProfile::Duration* checksumTime, ReadProfile::Duration* decompressTime)
{
    {
        const StageTimer timer(checksumTime);
        if (~accumulateChecksum(chunk.checksumSeed, chunk.data) != chunk.expectedChecksum) {
            throw std::runtime_error("FastVDB chunk checksum mismatch");
        }
    }
    const StageTimer timer(decompressTime);
    if (chunk.codec == SecondaryCompression::None) return std::move(chunk.data);
    std::size_t bytes = 0;
    if (blosc_cbuffer_validate(chunk.data.data(), chunk.data.size(), &bytes) ||
        bytes != chunk.rawSize) {
        throw std::runtime_error("Invalid FastVDB C-Blosc chunk");
    }
    if (chunk.codec == SecondaryCompression::Zstandard) {
        const auto* library = blosc_cbuffer_complib(chunk.data.data());
        if (!library || std::string_view(library) != BLOSC_ZSTD_LIBNAME) {
            throw std::runtime_error("Invalid FastVDB Zstandard chunk");
        }
        if (blosc_compname_to_compcode(BLOSC_ZSTD_COMPNAME) < 0) {
            throw std::runtime_error("This C-Blosc build does not support Zstandard");
        }
    }
    Bytes data(bytes);
    if (blosc_decompress_ctx(chunk.data.data(), data.data(), data.size(), 1) != int(bytes)) {
        throw std::runtime_error("Could not decompress FastVDB chunk");
    }
    return data;
}

Writer::Writer(const std::filesystem::path& path, std::uint16_t minorVersion, ContainerKind kind)
    : destination(path), minorVersion(minorVersion), kind(kind)
{
    const auto parent = destination.parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent);
    std::mt19937_64 random(std::random_device{}());
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    do {
        scratch = parent / (".smallcache-" + std::to_string(stamp) + "-" + std::to_string(random()));
    } while (!std::filesystem::create_directory(scratch));
    temporary = scratch / "frame";
    try {
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        stream.open(temporary, std::ios::binary | std::ios::trunc);
        writeBytes(stream, Bytes(headerSize, 0));
    } catch (...) {
        stream.exceptions(std::ios::goodbit);
        if (stream.is_open()) stream.close();
        cleanup(temporary, scratch);
        throw;
    }
}

Writer::~Writer()
{
    stream.exceptions(std::ios::goodbit);
    if (stream.is_open()) stream.close();
    cleanup(temporary, scratch);
}

void Writer::beginStream(std::string name, std::uint8_t components)
{
    if (name.size() > nameLimit || entries.size() >= gridLimit) {
        throw std::runtime_error("SmallCache directory exceeds format limits");
    }
    const auto offset = static_cast<std::uint64_t>(stream.tellp());
    if (!entries.empty()) entries.back().end = offset;
    entries.push_back({std::move(name), components, offset, 0});
}

void Writer::write(const Chunk& chunk)
{
    Bytes header;
    put(header, static_cast<std::uint8_t>(chunk.kind));
    put(header, static_cast<std::uint8_t>(chunk.codec));
    put(header, std::uint16_t{0});
    put(header, chunk.count);
    put(header, chunk.rawSize);
    put(header, static_cast<std::uint32_t>(chunk.data.size()));
    put(header, ~accumulateChecksum(accumulateChecksum(~0u, header), chunk.data));
    writeBytes(stream, header);
    writeBytes(stream, chunk.data);
}

void Writer::finish()
{
    if (entries.empty()) throw std::runtime_error("Cannot write an empty SmallCache directory");
    const auto directory = static_cast<std::uint64_t>(stream.tellp());
    entries.back().end = directory;
    for (const auto& entry : entries) {
        Bytes record;
        put(record, entry.begin);
        put(record, entry.end);
        put(record, entry.components);
        put(record, static_cast<std::uint16_t>(entry.name.size()));
        record.insert(record.end(), entry.name.begin(), entry.name.end());
        writeBytes(stream, record);
    }
    const auto size = static_cast<std::uint64_t>(stream.tellp());
    Bytes header;
    put(header, magic(kind));
    put(header, std::uint16_t{1});
    put(header, minorVersion);
    put(header, std::uint32_t{0});
    put(header, static_cast<std::uint32_t>(entries.size()));
    put(header, directory);
    put(header, size);
    stream.seekp(0);
    writeBytes(stream, header);
    stream.close();
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "Could not replace SmallCache file");
    }
#else
    std::filesystem::rename(temporary, destination);
#endif
}

Reader::Reader(const std::filesystem::path& path, ContainerKind kind)
    : stream(path, std::ios::binary), kind(kind)
{
    if (!stream) throw std::runtime_error("Could not open SmallCache file: " + path.string());
    stream.seekg(0, std::ios::end);
    const auto actualSize = static_cast<std::uint64_t>(stream.tellg());
    stream.seekg(0);
    const auto header = readBytes(stream, headerSize);
    std::span<const std::uint8_t> in(header);
    if (get<std::uint32_t>(in) != magic(kind)) {
        throw std::runtime_error(kind == ContainerKind::VDB ? "Not a SmallCache VDB file"
                                                           : "Not a SmallCache Geo file");
    }
    const auto majorVersion = get<std::uint16_t>(in);
    minorVersion = get<std::uint16_t>(in);
    const auto latestMinor = kind == ContainerKind::VDB ? zstandardMinorVersion : geometryLayoutMinorVersion;
    if (majorVersion != 1 || minorVersion > latestMinor || get<std::uint32_t>(in) != 0) {
        throw std::runtime_error("Unsupported SmallCache file version");
    }
    const auto count = get<std::uint32_t>(in);
    const auto directory = get<std::uint64_t>(in);
    const auto size = get<std::uint64_t>(in);
    if (size != actualSize || directory < headerSize || directory > size ||
        count == 0 || count > gridLimit || count > (size - directory) / 19) {
        throw std::runtime_error("Invalid SmallCache directory");
    }
    stream.seekg(static_cast<std::streamoff>(directory));
    std::uint64_t next = headerSize;
    for (unsigned i = 0; i < count; ++i) {
        const auto record = readBytes(stream, 19);
        in = record;
        StreamEntry entry;
        entry.begin = get<std::uint64_t>(in);
        entry.end = get<std::uint64_t>(in);
        entry.components = get<std::uint8_t>(in);
        const auto nameSize = get<std::uint16_t>(in);
        const bool validGeometryEntry = nameSize == 0
            ? entry.components == 0 || entry.components == 5 ||
              (minorVersion >= geometryLayoutMinorVersion && entry.components == geometryLayoutStream)
            : entry.components >= 1 && entry.components <= 4;
        const bool validEntry = kind == ContainerKind::VDB
            ? entry.components == 1 || entry.components == 3 : validGeometryEntry;
        if (entry.begin != next || entry.end <= entry.begin || entry.end > directory ||
            !validEntry || nameSize > nameLimit || nameSize > size - static_cast<std::uint64_t>(stream.tellg())) {
            throw std::runtime_error("Invalid SmallCache directory entry");
        }
        next = entry.end;
        const auto name = readBytes(stream, nameSize);
        entry.name.assign(name.begin(), name.end());
        entries.push_back(std::move(entry));
    }
    if (next != directory || static_cast<std::uint64_t>(stream.tellg()) != size) {
        throw std::runtime_error("Invalid SmallCache directory length");
    }
}

void Reader::beginStream(const StreamEntry& entry)
{
    stream.seekg(static_cast<std::streamoff>(entry.begin));
    remaining = entry.end - entry.begin;
}

Chunk Reader::read(ReadProfile* profile)
{
    if (remaining < chunkHeaderSize) throw std::runtime_error("Missing FastVDB chunk header");
    const auto read = [&](std::size_t size) {
        const StageTimer timer(profile ? &profile->fileRead : nullptr);
        return readBytes(stream, size);
    };
    auto header = read(chunkHeaderSize);
    std::span<const std::uint8_t> in(header);
    Chunk chunk;
    chunk.kind = static_cast<ChunkKind>(get<std::uint8_t>(in));
    chunk.codec = static_cast<SecondaryCompression>(get<std::uint8_t>(in));
    const auto flags = get<std::uint16_t>(in);
    chunk.count = get<std::uint32_t>(in);
    chunk.rawSize = get<std::uint32_t>(in);
    const auto bytes = get<std::uint32_t>(in);
    const auto crc = get<std::uint32_t>(in);
    const bool compressed = chunk.codec == SecondaryCompression::LZ4 ||
        (chunk.codec == SecondaryCompression::Zstandard &&
         (kind == ContainerKind::Geometry || minorVersion >= zstandardMinorVersion));
    if (flags || !chunk.count || !chunk.rawSize || chunk.rawSize > chunkLimit ||
        !bytes || bytes > remaining - chunkHeaderSize ||
        (chunk.codec == SecondaryCompression::None ? bytes != chunk.rawSize
         : !compressed || bytes < BLOSC_MIN_HEADER_LENGTH || bytes >= chunk.rawSize)) {
        throw std::runtime_error("Invalid FastVDB chunk header");
    }
    chunk.data = read(bytes);
    chunk.checksumSeed = accumulateChecksum(~0u, std::span(header).first(chunkHeaderSize - 4));
    chunk.expectedChecksum = crc;
    remaining -= chunkHeaderSize + bytes;
    return chunk;
}

} // namespace fastvdb
