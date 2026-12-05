#include "geometry.hpp"

#include "../src/binary.hpp"
#include "../src/checksum.hpp"

#include <GA/GA_AIFTuple.h>
#include <GA/GA_Defaults.h>
#include <GA/GA_ElementGroup.h>
#include <GA/GA_PolyCounts.h>
#include <GU/GU_Detail.h>
#include <GU/GU_PrimPoly.h>
#include <UT/UT_JSONParser.h>
#include <blosc.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <string_view>

namespace smallcache {
namespace {

using fastvdb::get;
using fastvdb::take;

constexpr std::uint32_t prototypeMagic = 0x47504353; // SCPG
constexpr std::size_t headerSize = 12;
constexpr auto metadataLimit = 64 * 1024;
constexpr std::size_t cornersPerQuad = 4;
constexpr std::size_t components = 3;
static_assert(std::endian::native == std::endian::little);

void require(bool valid, std::string_view problem)
{
    if (!valid) throw std::runtime_error("Experimental Geo: " + std::string(problem));
}

struct Stream {
    std::size_t rows = 0;
    std::size_t columns = 0;
    std::size_t width = 0;
    unsigned prediction = 0;
    std::span<const std::uint8_t> payload;
    std::vector<std::int32_t> values;

    bool present() const { return !payload.empty(); }
    std::size_t count() const { return rows * columns; }
};

enum StreamId : std::size_t {
    Positions, FirstUsePositions, Indices, PlanarIndices, Groups, VertexUV, PointUV, SeamLocations, SeamUV,
    StreamCount
};
constexpr std::array<std::string_view, StreamCount> streamNames{
    "positions", "positions_first_use", "indices", "indices_planar", "groups", "uv", "point_uv",
    "seam_locations", "seam_uv"
};

struct Frame {
    double positionStep = 0;
    double uvStep = 0;
    std::array<float, components> uvDefault{};
    std::vector<UT_StringHolder> groups;
    std::array<Stream, StreamCount> streams;
    std::size_t points = 0;
    std::size_t quads = 0;
};

int64 integer(UT_JSONParser& parser)
{
    int64 value = 0;
    require(parser.parseInteger(value), "expected an integer in the metadata");
    return value;
}

double number(UT_JSONParser& parser)
{
    fpreal64 value = 0;
    require(parser.parseReal(value) && std::isfinite(value), "expected a finite number in the metadata");
    return value;
}

UT_StringHolder string(UT_JSONParser& parser)
{
    UT_StringHolder value;
    require(parser.parseString(value), "expected a string in the metadata");
    return value;
}

Stream parseStream(UT_JSONParser& parser, std::span<const std::uint8_t>& payload)
{
    bool error = false;
    require(parser.parseBeginArray(error) && parser.parseBeginArray(error), "invalid stream descriptor");
    const auto rows = integer(parser);
    const auto columns = integer(parser);
    require(parser.parseEndArray(error), "expected two stream dimensions");
    const auto dtype = string(parser);
    std::size_t width = 0;
    if (dtype == "|i1") width = 1;
    else if (dtype == "<i2") width = 2;
    else if (dtype == "<i4") width = 4;
    require(width != 0, "unsupported stream storage");
    const auto prediction = integer(parser);
    const auto storedSize = integer(parser);
    require(parser.parseEndArray(error) && !error && prediction >= 0 && prediction <= 3 &&
            storedSize >= BLOSC_MIN_HEADER_LENGTH && static_cast<std::uint64_t>(storedSize) <= payload.size(),
            "invalid stream size or prediction");
    require(rows > 0 && columns > 0 && static_cast<std::uint64_t>(rows) <=
            BLOSC_MAX_BUFFERSIZE / width / static_cast<std::uint64_t>(columns),
            "invalid decoded stream dimensions");
    return {static_cast<std::size_t>(rows), static_cast<std::size_t>(columns), width,
            static_cast<unsigned>(prediction), take(payload, static_cast<std::size_t>(storedSize)), {}};
}

Frame parseFrame(std::span<const std::uint8_t> metadata, std::span<const std::uint8_t> payload)
{
    UT_AutoJSONParser input(reinterpret_cast<const char*>(metadata.data()), metadata.size());
    auto& parser = input.parser();
    Frame frame;
    std::set<std::string> fields;
    auto field = parser.beginMap();
    for (; !field.atEnd(); ++field) {
        UT_StringHolder key;
        require(field.getKey(key) && fields.insert(key.toStdString()).second, "duplicate or invalid metadata field");
        if (key == "position_step") {
            frame.positionStep = number(parser);
        } else if (key == "uv_step") {
            frame.uvStep = number(parser);
        } else if (key == "polygon") {
            require(string(parser) == "closed quads", "only closed quads are supported");
        } else if (key == "uv_qualifier") {
            require(string(parser) == "Texture Coord", "unsupported UV qualifier");
        } else if (key == "uv_default") {
            bool error = false;
            require(parser.parseBeginArray(error), "invalid UV default");
            for (auto& value : frame.uvDefault) {
                const auto component = number(parser);
                require(std::abs(component) <= std::numeric_limits<float>::max(), "UV default exceeds Float32 range");
                value = static_cast<float>(component);
            }
            require(parser.parseEndArray(error) && !error, "invalid UV default");
        } else if (key == "groups") {
            bool error = false;
            require(parser.parseBeginArray(error), "invalid primitive group list");
            std::set<std::string> names;
            while (!parser.parseEndArray(error)) {
                require(!error && frame.groups.size() < 32, "invalid primitive group list");
                auto name = string(parser);
                const auto text = name.toStdString();
                require(!text.empty() && text.find('\0') == std::string::npos &&
                        names.insert(text).second, "invalid or duplicate primitive group name");
                frame.groups.push_back(std::move(name));
            }
            require(!error, "invalid primitive group list");
        } else if (key == "streams") {
            // The prototype lays out payloads in the order the stream keys appear in JSON.
            auto item = parser.beginMap();
            for (; !item.atEnd(); ++item) {
                UT_StringHolder name;
                require(item.getKey(name), "invalid stream name");
                const auto found = std::ranges::find(streamNames, name.toStdString());
                require(found != streamNames.end(), "unknown stream");
                auto& stream = frame.streams[static_cast<std::size_t>(found - streamNames.begin())];
                require(!stream.present(), "duplicate stream");
                stream = parseStream(parser, payload);
            }
            require(!item.getErrorState() && payload.empty(), "invalid stream directory or trailing payload");
        } else {
            require(false, "unknown metadata field");
        }
    }
    require(!field.getErrorState() && fields.size() == 7 && frame.positionStep > 0 && frame.uvStep > 0,
            "incomplete metadata or invalid quantization steps");
    const auto& streams = frame.streams;
    const auto shape = [&](StreamId id, std::size_t rows, std::size_t columns) {
        return streams[id].present() && streams[id].rows == rows && streams[id].columns == columns;
    };
    const bool ordered = streams[FirstUsePositions].present();
    const bool planar = streams[PlanarIndices].present();
    require(ordered != streams[Positions].present() && planar != streams[Indices].present(),
            "expected one positions stream and one connectivity stream");
    frame.points = ordered ? streams[FirstUsePositions].columns : streams[Positions].rows;
    frame.quads = planar ? streams[PlanarIndices].columns : streams[Indices].rows;
    require((ordered ? shape(FirstUsePositions, components, frame.points)
                     : shape(Positions, frame.points, components)) &&
            (planar ? shape(PlanarIndices, cornersPerQuad, frame.quads)
                    : shape(Indices, frame.quads, cornersPerQuad)) &&
            shape(Groups, frame.quads, 1), "inconsistent position, connectivity or group dimensions");
    const auto corners = frame.quads * cornersPerQuad;
    const bool perPoint = streams[PointUV].present();
    const bool seams = streams[SeamLocations].present();
    const auto seamCount = streams[SeamLocations].rows;
    require(perPoint != streams[VertexUV].present() &&
            (perPoint ? shape(PointUV, frame.points, components) : shape(VertexUV, corners, components)) &&
            seams == streams[SeamUV].present() &&
            (!seams || (perPoint && seamCount <= corners && shape(SeamLocations, seamCount, 1) &&
                        shape(SeamUV, seamCount, components))), "inconsistent UV or seam dimensions");
    return frame;
}

std::int32_t wrappedAdd(std::int32_t a, std::int32_t b)
{
    // The Python prototype reconstructs integer prefixes modulo 2^32.
    return std::bit_cast<std::int32_t>(std::uint32_t(a) + std::uint32_t(b));
}

void decodeStream(Stream& stream)
{
    if (!stream.present()) return;
    const auto size = stream.count() * stream.width;
    const auto* compressed = stream.payload.data();
    std::size_t decodedSize = 0;
    require(blosc_cbuffer_validate(compressed, stream.payload.size(), &decodedSize) == 0 && decodedSize == size,
            "invalid C-Blosc stream");
    std::size_t rawSize = 0, storedSize = 0, blockSize = 0;
    blosc_cbuffer_sizes(compressed, &rawSize, &storedSize, &blockSize);
    require(storedSize == stream.payload.size(), "C-Blosc stream length does not match the directory");
    stream.values.resize(stream.count());
    if (stream.width == sizeof(std::int32_t)) {
        require(blosc_decompress_ctx(compressed, stream.values.data(), size, 1) == static_cast<int>(size),
                "could not decompress stream");
    } else {
        const auto narrow = [&]<class T> {
            std::vector<T> values(stream.count());
            require(blosc_decompress_ctx(compressed, values.data(), size, 1) == static_cast<int>(size),
                    "could not decompress stream");
            std::ranges::copy(values, stream.values.begin());
        };
        if (stream.width == 1) narrow.operator()<std::int8_t>();
        else narrow.operator()<std::int16_t>();
    }
    auto& values = stream.values;
    const auto columns = stream.columns;
    if (stream.prediction & 2) {
        for (std::size_t i = columns; i < values.size(); ++i) values[i] = wrappedAdd(values[i], values[i - columns]);
    }
    if (stream.prediction & 1) {
        for (std::size_t i = 0; i < values.size(); i += columns) {
            for (std::size_t c = 1; c < columns; ++c) values[i + c] = wrappedAdd(values[i + c], values[i + c - 1]);
        }
    }
}

std::vector<std::int32_t> cornerPointIndices(Frame& frame)
{
    const auto corners = frame.quads * cornersPerQuad;
    if (frame.streams[Indices].present()) return std::move(frame.streams[Indices].values);
    const auto& planar = frame.streams[PlanarIndices].values;
    std::vector<std::int32_t> indices(corners);
    tbb::parallel_for(std::size_t{0}, frame.quads, [&](std::size_t quad) {
        for (std::size_t c = 0; c < cornersPerQuad; ++c) {
            indices[quad * cornersPerQuad + c] = planar[c * frame.quads + quad];
        }
    });
    return indices;
}

float expandCoordinate(std::int32_t value, double step)
{
    const double scaled = double(value) * step;
    require(std::abs(scaled) <= std::numeric_limits<float>::max(), "decoded coordinate exceeds Float32 range");
    return static_cast<float>(scaled);
}

std::vector<UT_Vector3> pointPositions(const Frame& frame, const std::vector<std::int32_t>& indices)
{
    std::vector<UT_Vector3> output(frame.points);
    if (!frame.streams[FirstUsePositions].present()) {
        const auto& values = frame.streams[Positions].values;
        tbb::parallel_for(std::size_t{0}, frame.points, [&](std::size_t point) {
            for (std::size_t c = 0; c < components; ++c) {
                output[point][c] = expandCoordinate(values[point * components + c], frame.positionStep);
            }
        });
        return output;
    }
    const auto& values = frame.streams[FirstUsePositions].values;
    std::vector<std::uint8_t> seen(frame.points, 0);
    std::array<std::int32_t, components> prefix{};
    std::size_t cursor = 0;
    for (const auto point : indices) {
        if (seen[point]) continue;
        seen[point] = 1;
        for (std::size_t c = 0; c < components; ++c) {
            const auto code = std::uint32_t(values[c * frame.points + cursor]);
            const auto delta = std::bit_cast<std::int32_t>((code >> 1) ^ (0u - (code & 1)));
            prefix[c] = wrappedAdd(prefix[c], delta);
            output[point][c] = expandCoordinate(prefix[c], frame.positionStep);
        }
        ++cursor;
    }
    require(cursor == frame.points, "first-use positions require every point to be referenced");
    return output;
}

std::vector<float> vertexUVs(const Frame& frame, const std::vector<std::int32_t>& indices)
{
    const bool perPoint = frame.streams[PointUV].present();
    const auto& values = frame.streams[perPoint ? PointUV : VertexUV].values;
    std::vector<float> uv(indices.size() * components);
    tbb::parallel_for(std::size_t{0}, indices.size(), [&](std::size_t corner) {
        const auto from = perPoint ? static_cast<std::size_t>(indices[corner]) : corner;
        for (std::size_t c = 0; c < components; ++c) {
            uv[corner * components + c] = expandCoordinate(values[from * components + c], frame.uvStep);
        }
    });
    const auto& locations = frame.streams[SeamLocations].values;
    const auto& seams = frame.streams[SeamUV].values;
    std::int32_t previous = -1;
    for (std::size_t i = 0; i < locations.size(); ++i) {
        const auto corner = locations[i];
        require(corner > previous && static_cast<std::size_t>(corner) < indices.size(), "invalid UV seam index");
        previous = corner;
        for (std::size_t c = 0; c < components; ++c) {
            uv[corner * components + c] = expandCoordinate(seams[i * components + c], frame.uvStep);
        }
    }
    return uv;
}

void rebuild(Frame& frame, GU_Detail& detail, const Check& check)
{
    const auto indices = cornerPointIndices(frame);
    for (const auto point : indices) {
        require(point >= 0 && static_cast<std::size_t>(point) < frame.points, "invalid point index in connectivity");
    }
    const auto points = pointPositions(frame, indices);
    if (check) check();
    const auto uv = vertexUVs(frame, indices);
    const auto& memberships = frame.streams[Groups].values;
    for (const auto mask : memberships) {
        require((std::uint64_t(std::uint32_t(mask)) >> frame.groups.size()) == 0, "unknown primitive group bit");
    }
    if (check) check();

    detail.clearAndDestroy();
    GA_PolyCounts counts;
    counts.append(cornersPerQuad, static_cast<GA_Size>(frame.quads));
    const auto first = GU_PrimPoly::buildBlock(&detail, points.data(), static_cast<GA_Size>(points.size()),
                                              counts, indices.data());
    require(first != GA_INVALID_OFFSET, "Houdini could not build the quad mesh");

    auto* attribute = detail.addFloatTuple(GA_ATTRIB_VERTEX, UT_StringHolder("uv"), components,
                                           GA_Defaults(frame.uvDefault.data(), components));
    require(attribute && attribute->getAIFTuple(), "Houdini could not create vertex UVs");
    attribute->setTypeInfo(GA_TYPE_TEXTURE_COORD);
    require(attribute->getAIFTuple()->setRange(attribute, detail.getVertexRange(), uv.data(), 0, components),
            "Houdini could not populate vertex UVs");
    std::vector<GA_PrimitiveGroup*> groups;
    for (const auto& name : frame.groups) {
        auto* group = detail.newPrimitiveGroup(name);
        require(group && group->getName() == name, "Houdini could not create the primitive group");
        groups.push_back(group);
    }
    for (std::size_t quad = 0; quad < frame.quads; ++quad) {
        for (auto mask = std::uint32_t(memberships[quad]); mask != 0; mask &= mask - 1) {
            groups[std::countr_zero(mask)]->addOffset(first + static_cast<GA_Size>(quad));
        }
    }
    if (check) check();
}

} // namespace

void loadExperimentalGeo(const std::filesystem::path& path, GU_Detail& detail, const Check& check)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    require(static_cast<bool>(file), "could not open the prototype file");
    const auto length = static_cast<std::streamoff>(file.tellg());
    require(length >= static_cast<std::streamoff>(headerSize) &&
            static_cast<std::uint64_t>(length) <= std::numeric_limits<std::uint32_t>::max(),
            "invalid prototype file size");
    std::array<std::uint8_t, headerSize> header{};
    file.seekg(0);
    file.read(reinterpret_cast<char*>(header.data()), header.size());
    std::span<const std::uint8_t> fields(header);
    require(static_cast<bool>(file) && get<std::uint32_t>(fields) == prototypeMagic, "expected a .scgeo-probe file");
    const auto metadataSize = get<std::uint32_t>(fields);
    const auto expectedChecksum = get<std::uint32_t>(fields);
    const auto bodySize = static_cast<std::size_t>(length) - headerSize;
    require(metadataSize > 0 && metadataSize <= metadataLimit && metadataSize < bodySize,
            "invalid prototype metadata size");
    std::vector<std::uint8_t> body(bodySize);
    file.read(reinterpret_cast<char*>(body.data()), static_cast<std::streamsize>(body.size()));
    require(static_cast<bool>(file) && ~fastvdb::accumulateChecksum(~0u, body) == expectedChecksum,
            "prototype checksum mismatch or truncated file");
    if (check) check();
    const std::span<const std::uint8_t> bytes(body);
    auto frame = parseFrame(bytes.first(metadataSize), bytes.subspan(metadataSize));
    tbb::parallel_for(std::size_t{0}, frame.streams.size(), [&](std::size_t i) { decodeStream(frame.streams[i]); });
    if (check) check();
    rebuild(frame, detail, check);
}

} // namespace smallcache
