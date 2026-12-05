#include "geometry_layout.hpp"
#include "binary.hpp"

#include <tbb/parallel_for.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace smallcache {
namespace {

using namespace fastvdb;

constexpr std::size_t valuesPerChunk = 256 * 1024;
constexpr std::size_t positionWidth = 3;
constexpr std::uint32_t none = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t twinSearchLimit = 32;
constexpr std::size_t candidateSearchLimit = 8;
constexpr std::uint32_t candidateSymbols = 3;
constexpr std::uint32_t symbolBase = 5;

enum ConnectivityMode : std::uint32_t { connectivityAbsent = 0, connectivityDelta = 1, connectivityTopology = 2 };
enum PredictionMode : std::uint32_t { predictionNone = 0, predictionParallelogram = 1 };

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

// Packs integer codes as planar columns of minimal width. Each chunk holds whole tuples.
// With tryPlain, a bit-shuffled and a plain variant are compressed and the smaller one is kept.
// Chunks are built in order and compressed in parallel.
template<class T>
std::vector<Chunk> encode(ChunkKind kind, std::span<const T> values, std::uint32_t columns,
                          bool delta, SecondaryCompression compression, const Check& check,
                          bool tryPlain = false)
{
    requireLayout(columns > 0 && columns <= valuesPerChunk && values.size() % columns == 0);
    struct Pending {
        Bytes bytes;
        std::uint32_t count;
        unsigned width;
    };
    std::vector<Pending> pending;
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
        pending.push_back({std::move(bytes), static_cast<std::uint32_t>(count), width});
    }
    std::vector<Chunk> chunks(pending.size());
    std::vector<Chunk> plain(pending.size());
    const bool both = tryPlain && compression != SecondaryCompression::None;
    const int level = geoZstdLevel();
    tbb::parallel_for(std::size_t{0}, pending.size() * (both ? 2 : 1), [&](std::size_t task) {
        const GeoZstdLevelScope scope(level);
        const auto& [bytes, total, width] = pending[both ? task / 2 : task];
        if (!both) {
            chunks[task] = pack(kind, total, bytes, compression, width);
            return;
        }
        // Even tasks keep the shuffled variant; odd tasks compress the plain one.
        auto chunk = pack(kind, total, bytes, compression, task % 2 ? 0 : width);
        if (task % 2 == 0) chunks[task / 2] = std::move(chunk);
        else plain[task / 2] = std::move(chunk);
    });
    if (both) {
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            if (plain[i].data.size() < chunks[i].data.size()) chunks[i] = std::move(plain[i]);
        }
    }
    return chunks;
}

template<class T>
void decode(Chunk chunk, std::vector<T>& values, std::uint32_t columns, bool delta)
{
    const auto count = chunk.count;
    requireLayout(count > 0 && count <= valuesPerChunk && columns > 0 && count % columns == 0);
    const auto width = chunk.rawSize / count;
    requireLayout((width == 1 || width == 2 || width == 4) && chunk.rawSize == width * count);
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

void append(std::vector<Chunk>& to, std::vector<Chunk>&& from)
{
    for (auto& chunk : from) to.push_back(std::move(chunk));
}

// ---------------------------------------------------------------------------------------------
// Parallelogram prediction over polygon traversal order.
// ---------------------------------------------------------------------------------------------

// Visits every referenced point at its first occurrence in corner order, then unreferenced points
// in index order. `values` holds `width` integers per point in original point order. When encoding,
// `codes` receives ZigZag residuals in visit order; when decoding, it supplies them and `values`
// is filled. All arithmetic is modulo 2^32 except the midpoint, which uses a 64-bit sum.
template<bool Encode>
void predictPoints(std::span<const std::uint32_t> corners, std::span<const std::uint32_t> sizes,
                   std::size_t points, unsigned width, std::span<std::int32_t> values,
                   std::vector<std::uint32_t>& codes, const Check& check)
{
    std::vector<std::uint8_t> done(points);
    if constexpr (Encode) codes.reserve(points * width);
    std::size_t next = 0;
    std::uint32_t previous = none;
    std::array<std::uint32_t, 4> predicted{};
    const auto visit = [&](std::uint32_t point, bool predictFromRing, std::uint32_t a, std::uint32_t b,
                           std::uint32_t c) {
        auto* value = values.data() + std::size_t(point) * width;
        const bool da = predictFromRing && done[a], db = predictFromRing && done[b],
                   dc = predictFromRing && done[c];
        for (unsigned i = 0; i < width; ++i) {
            const auto at = [&](std::uint32_t p) { return std::bit_cast<std::uint32_t>(values[std::size_t(p) * width + i]); };
            std::uint32_t guess = 0;
            if (da && db && dc) guess = at(a) + at(c) - at(b);
            else if (da && dc) {
                guess = static_cast<std::uint32_t>(
                    (std::int64_t(std::bit_cast<std::int32_t>(at(a))) + std::bit_cast<std::int32_t>(at(c))) >> 1);
            } else if (da) guess = at(a);
            else if (previous != none) guess = at(previous);
            predicted[i] = guess;
        }
        for (unsigned i = 0; i < width; ++i) {
            if constexpr (Encode) {
                codes.push_back(zigzag(std::bit_cast<std::uint32_t>(value[i]) - predicted[i]));
            } else {
                value[i] = std::bit_cast<std::int32_t>(predicted[i] + unzigzag(codes[next * width + i]));
            }
        }
        ++next;
        done[point] = 1;
        previous = point;
    };
    std::size_t position = 0, polygon = 0;
    for (const auto size : sizes) {
        if ((++polygon & 0xfff) == 0 && check) check();
        const auto ring = corners.subspan(position, size);
        for (std::size_t k = 0; k < size; ++k) {
            const auto point = ring[k];
            if (done[point]) continue;
            visit(point, true, ring[(k + size - 1) % size], ring[(k + 2 * size - 2) % size],
                  ring[(k + 3 * size - 3) % size]);
        }
        position += size;
    }
    for (std::size_t point = 0; point < points; ++point) {
        if (!done[point]) visit(static_cast<std::uint32_t>(point), false, 0, 0, 0);
    }
}

// ---------------------------------------------------------------------------------------------
// Topology coder.
// ---------------------------------------------------------------------------------------------

class Fenwick {
public:
    explicit Fenwick(std::size_t size) : tree(size + 1), count(size)
    {
        top = 1;
        while (top * 2 <= size) top *= 2;
    }
    void add(std::size_t index, int delta)
    {
        for (++index; index <= count; index += index & (~index + 1)) tree[index] += delta;
    }
    // Sum over [0, end).
    std::size_t prefix(std::size_t end) const
    {
        std::int64_t sum = 0;
        for (; end > 0; end -= end & (~end + 1)) sum += tree[end];
        return static_cast<std::size_t>(sum);
    }
    // Index of the (rank + 1)-th set element in ascending order. rank must be below the total.
    std::size_t select(std::size_t rank) const
    {
        std::size_t position = 0;
        for (auto step = top; step != 0; step >>= 1) {
            const auto next = position + step;
            if (next <= count && static_cast<std::size_t>(tree[next]) <= rank) {
                position = next;
                rank -= static_cast<std::size_t>(tree[next]);
            }
        }
        return position;
    }

private:
    std::vector<std::int32_t> tree;
    std::size_t count, top;
};

// Open-addressed map from original point number to dense first-use index.
class PointMap {
public:
    PointMap() : slots(1024, empty) {}
    std::uint32_t find(std::uint32_t key) const
    {
        for (auto i = home(key);; i = (i + 1) & (slots.size() - 1)) {
            if (slots[i] == empty) return none;
            if (static_cast<std::uint32_t>(slots[i] >> 32) == key) return static_cast<std::uint32_t>(slots[i]);
        }
    }
    void insert(std::uint32_t key, std::uint32_t value)
    {
        if ((++used) * 2 > slots.size()) grow();
        place(key, value);
    }

private:
    static constexpr std::uint64_t empty = ~std::uint64_t{0};
    std::vector<std::uint64_t> slots;
    std::size_t used = 0;
    std::size_t home(std::uint32_t key) const
    {
        return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> 20) & (slots.size() - 1);
    }
    void place(std::uint32_t key, std::uint32_t value)
    {
        auto i = home(key);
        while (slots[i] != empty) i = (i + 1) & (slots.size() - 1);
        slots[i] = (std::uint64_t(key) << 32) | value;
    }
    void grow()
    {
        std::vector<std::uint64_t> old(slots.size() * 2, empty);
        old.swap(slots);
        for (const auto slot : old) {
            if (slot != empty) place(static_cast<std::uint32_t>(slot >> 32), static_cast<std::uint32_t>(slot));
        }
    }
};

struct TopologyStreams {
    std::vector<std::uint32_t> start;     // recency rank of the open edge that supplies a polygon's first corner
    std::vector<std::uint32_t> symbols;   // base-5 triples of corner symbols, one byte value per triple
    std::vector<std::uint32_t> explicitly; // most-recently-used rank of already seen points
    std::vector<std::uint32_t> newPoints; // ZigZag(point - (largest point so far + 1)), modulo 2^32
};

// State shared by encoder and decoder. Points are indexed densely in order of first use.
class Front {
public:
    explicit Front(std::size_t corners)
        : point(corners), next(corners, none), target(corners), openEdges(corners), recent(corners) {}

    std::vector<std::uint32_t> point;    // dense point of each corner
    std::vector<std::uint32_t> next;     // next edge in the incoming list of the same target point
    std::vector<std::uint32_t> target;   // dense target point of the open edge starting at a corner
    std::vector<std::uint32_t> ids;      // original number of each dense point
    std::vector<std::uint32_t> lastUse;  // last corner that used a dense point
    std::vector<std::uint32_t> head;     // newest open edge ending at a dense point
    PointMap dense;
    Fenwick openEdges, recent;
    std::size_t openCount = 0, distinct = 0;
    std::uint64_t base = 0;              // largest original point number seen plus one

    std::uint32_t create(std::uint32_t id)
    {
        const auto index = static_cast<std::uint32_t>(ids.size());
        ids.push_back(id);
        lastUse.push_back(none);
        head.push_back(none);
        dense.insert(id, index);
        base = std::max<std::uint64_t>(base, std::uint64_t(id) + 1);
        return index;
    }

    // Points that an earlier polygon reaches with an open edge into `from`, i.e. points x for which
    // the new polygon's edge from -> x would be the reverse of an open edge. Closing corners prefer
    // points that also have an open edge from the polygon's first corner.
    std::size_t candidates(std::uint32_t from, bool closing, std::uint32_t first,
                           std::array<std::uint32_t, candidateSymbols>& out) const
    {
        std::array<std::uint32_t, candidateSearchLimit> list;
        std::size_t count = 0;
        for (auto e = head[from]; e != none && count < list.size(); e = next[e]) list[count++] = point[e];
        if (closing && count > 1) {
            const auto preferred = [&](std::uint32_t x) {
                std::size_t steps = 0;
                for (auto e = head[x]; e != none && steps < candidateSearchLimit; e = next[e], ++steps) {
                    if (point[e] == first) return true;
                }
                return false;
            };
            std::stable_partition(list.begin(), list.begin() + count, preferred);
        }
        count = std::min<std::size_t>(count, candidateSymbols);
        std::copy_n(list.begin(), count, out.begin());
        return count;
    }

    void touch(std::size_t corner, std::uint32_t densePoint)
    {
        if (lastUse[densePoint] != none) recent.add(lastUse[densePoint], -1);
        else ++distinct;
        recent.add(corner, 1);
        lastUse[densePoint] = static_cast<std::uint32_t>(corner);
        point[corner] = densePoint;
    }

    void finish(std::size_t begin, std::size_t size)
    {
        for (std::size_t j = 0; j < size; ++j) {
            const auto edge = static_cast<std::uint32_t>(begin + j);
            const auto from = point[edge];
            const auto to = point[begin + (j + 1) % size];
            // Look for an open edge to -> from.
            std::uint32_t previous = none, found = none;
            std::size_t steps = 0;
            for (auto e = head[from]; e != none && steps < twinSearchLimit; previous = e, e = next[e], ++steps) {
                if (point[e] == to) { found = e; break; }
            }
            if (found != none) {
                (previous == none ? head[from] : next[previous]) = next[found];
                openEdges.add(found, -1);
                --openCount;
            } else {
                target[edge] = to;
                next[edge] = head[to];
                head[to] = edge;
                openEdges.add(edge, 1);
                ++openCount;
            }
        }
    }
};

std::uint32_t symbolDigit(std::uint32_t group, std::size_t index)
{
    for (std::size_t i = 0; i < index; ++i) group /= symbolBase;
    return group % symbolBase;
}

// Encoder (Encode) or decoder of the polygon corner stream. The encoder reads `corners`; the decoder
// writes them. Corner 0 of a polygon is coded as NEW (0), EXPLICIT (1) or START (2); other corners as
// NEW, EXPLICIT or candidate 0..2 (symbols 2..4).
template<bool Encode>
void walkTopology(std::span<const std::uint32_t> sizes, std::span<const std::uint32_t> input,
                  std::vector<std::uint32_t>& output, TopologyStreams& io, const Check& check)
{
    std::uint64_t total = 0, groups = 0;
    for (const auto size : sizes) {
        total += size;
        groups += (std::uint64_t(size) + 2) / 3;
    }
    requireLayout(total < none && (Encode ? input.size() == total : groups == io.symbols.size()));
    if constexpr (!Encode) output.assign(total, 0);
    Front front(total);
    std::size_t position = 0, polygon = 0, startAt = 0, symbolAt = 0, explicitAt = 0, newAt = 0;
    std::array<std::uint32_t, candidateSymbols> candidate{};
    for (const auto size : sizes) {
        if ((++polygon & 0xfff) == 0 && check) check();
        std::uint32_t group = 0, weight = 1, digits = 0;
        std::uint32_t first = none, previous = none;
        for (std::size_t k = 0; k < size; ++k) {
            std::uint32_t symbol = 0, v = none;
            if constexpr (Encode) {
                const auto id = input[position + k];
                v = front.dense.find(id);
                if (v == none) {
                    io.newPoints.push_back(zigzag(id - static_cast<std::uint32_t>(front.base)));
                    v = front.create(id);
                    symbol = 0;
                } else if (k == 0) {
                    if (front.head[v] != none) {
                        symbol = 2;
                        io.start.push_back(static_cast<std::uint32_t>(
                            front.openCount - front.openEdges.prefix(std::size_t(front.head[v]) + 1)));
                    } else {
                        symbol = 1;
                    }
                } else {
                    const auto count = front.candidates(previous, k + 1 == size, first, candidate);
                    symbol = 1;
                    for (std::size_t j = 0; j < count; ++j) {
                        if (candidate[j] == v) { symbol = 2 + static_cast<std::uint32_t>(j); break; }
                    }
                }
                if (symbol == 1) {
                    io.explicitly.push_back(static_cast<std::uint32_t>(
                        front.distinct - front.recent.prefix(std::size_t(front.lastUse[v]) + 1)));
                }
                group += symbol * weight;
                weight *= symbolBase;
                if (++digits == 3 || k + 1 == size) {
                    io.symbols.push_back(group);
                    group = 0, weight = 1, digits = 0;
                }
            } else {
                if (k % 3 == 0) {
                    requireLayout(symbolAt < io.symbols.size() && io.symbols[symbolAt] < 125);
                    group = io.symbols[symbolAt++];
                }
                symbol = symbolDigit(group, k % 3);
                if (symbol == 0) {
                    requireLayout(newAt < io.newPoints.size());
                    const auto id = static_cast<std::uint32_t>(front.base) + unzigzag(io.newPoints[newAt++]);
                    requireLayout(front.dense.find(id) == none);
                    v = front.create(id);
                } else if (symbol == 1) {
                    requireLayout(explicitAt < io.explicitly.size());
                    const auto rank = io.explicitly[explicitAt++];
                    requireLayout(rank < front.distinct);
                    v = front.point[front.recent.select(front.distinct - 1 - rank)];
                } else if (k == 0) {
                    requireLayout(symbol == 2 && startAt < io.start.size());
                    const auto rank = io.start[startAt++];
                    requireLayout(rank < front.openCount);
                    v = front.target[front.openEdges.select(front.openCount - 1 - rank)];
                } else {
                    const auto count = front.candidates(previous, k + 1 == size, first, candidate);
                    requireLayout(symbol - 2 < count);
                    v = candidate[symbol - 2];
                }
            }
            if (k == 0) first = v;
            front.touch(position + k, v);
            if constexpr (!Encode) output[position + k] = front.ids[v];
            previous = v;
        }
        front.finish(position, size);
        position += size;
    }
    if constexpr (!Encode) {
        requireLayout(startAt == io.start.size() && symbolAt == io.symbols.size() &&
                      explicitAt == io.explicitly.size() && newAt == io.newPoints.size());
    }
}


std::vector<Chunk> encodeTopology(std::span<const std::uint32_t> corners, std::span<const std::uint32_t> sizes,
                                  SecondaryCompression compression, const Check& check)
{
    TopologyStreams io;
    std::vector<std::uint32_t> unused;
    walkTopology<true>(sizes, corners, unused, io, check);
    std::vector<Chunk> chunks;
    append(chunks, encode(ChunkKind::TopologyStart, std::span<const std::uint32_t>(io.start), 1, false,
                          compression, check, true));
    append(chunks, encode(ChunkKind::TopologySymbols, std::span<const std::uint32_t>(io.symbols), 1, false,
                          compression, check, true));
    append(chunks, encode(ChunkKind::TopologyExplicit, std::span<const std::uint32_t>(io.explicitly), 1, false,
                          compression, check, true));
    append(chunks, encode(ChunkKind::TopologyNewPoints, std::span<const std::uint32_t>(io.newPoints), 1, false,
                          compression, check, true));
    return chunks;
}

bool uniformSizes(std::span<const std::uint32_t> sizes, std::uint32_t width)
{
    return std::ranges::all_of(sizes, [&](std::uint32_t size) { return size == width; });
}

// Tries parallelogram prediction of per-point integer tuples in `values` (original point order).
std::vector<Chunk> predictedChunks(ChunkKind kind, std::span<const std::int32_t> values, unsigned width,
                                   std::span<const std::uint32_t> corners, std::span<const std::uint32_t> sizes,
                                   SecondaryCompression compression, const Check& check)
{
    std::vector<std::int32_t> copy(values.begin(), values.end());
    std::vector<std::uint32_t> codes;
    predictPoints<true>(corners, sizes, values.size() / width, width, copy, codes, check);
    return encode(kind, std::span<const std::uint32_t>(codes), width, false, compression, check);
}

} // namespace

void writeGeoLayout(Writer& writer, const GeoLayout& layout, SecondaryCompression compression, const Check& check)
{
    const auto& corners = layout.cornerPoints;
    const auto cornerSpan = std::span<const std::uint32_t>(corners);
    const auto sizes = std::span<const std::uint32_t>(layout.polygonSizes);
    std::uint64_t sizeTotal = 0;
    for (const auto size : sizes) sizeTotal += size;
    const bool structured = !corners.empty() && !sizes.empty() && sizeTotal == corners.size() &&
                            corners.size() < none;
    std::uint32_t largestCorner = 0;
    for (const auto corner : corners) largestCorner = std::max(largestCorner, corner);
    const std::size_t positionPoints = layout.positions.size() / positionWidth;
    const std::size_t uvPoints = layout.uvWidth ? layout.pointUV.size() / layout.uvWidth : 0;
    const auto referencesFit = [&](std::size_t points) { return points > 0 && largestCorner < points; };

    // Connectivity.
    std::uint32_t connectivityKind = connectivityAbsent;
    std::vector<Chunk> connectivity;
    if (!corners.empty()) {
        connectivity = encode(ChunkKind::ConnectivityDelta, cornerSpan, 1, true, compression, check);
        connectivityKind = connectivityDelta;
        if (structured) {
            auto topology = encodeTopology(cornerSpan, sizes, compression, check);
            if (storedBytes(topology) < storedBytes(connectivity)) {
                connectivity = std::move(topology);
                connectivityKind = connectivityTopology;
            }
        }
    }

    // Positions.
    std::vector<Chunk> orders, positions;
    std::uint32_t positionKind = predictionNone;
    if (!layout.positions.empty()) {
        const auto all = std::span(layout.positions);
        if (!corners.empty()) {
            const auto order = firstUse(corners, positionPoints);
            const auto reordered = gatherPositions(all, order);
            positions = encode(ChunkKind::Positions, std::span(reordered), positionWidth, true, compression, check);
            if (structured && referencesFit(positionPoints)) {
                auto predicted = predictedChunks(ChunkKind::Positions, all, positionWidth, cornerSpan, sizes,
                                                 compression, check);
                if (storedBytes(predicted) < storedBytes(positions)) {
                    positions = std::move(predicted);
                    positionKind = predictionParallelogram;
                }
            }
        } else {
            positions = encode(ChunkKind::Positions, all, positionWidth, true, compression, check);
            if (!layout.spatialOrder.empty()) {
                const auto reordered = gatherPositions(all, layout.spatialOrder);
                auto spatial = encode(ChunkKind::Positions, std::span(reordered), positionWidth,
                                      true, compression, check);
                auto order = encode(ChunkKind::PointOrder, std::span(layout.spatialOrder), 1,
                                    true, compression, check);
                if (storedBytes(spatial) + storedBytes(order) < storedBytes(positions)) {
                    orders = std::move(order);
                    positions = std::move(spatial);
                }
            }
        }
    }

    // UVs.
    std::vector<Chunk> uvs, seamCorners, seamUV;
    std::uint32_t uvKind = predictionNone;
    if (layout.uvWidth != 0) {
        uvs = encode(ChunkKind::PointUV, std::span(layout.pointUV), layout.uvWidth, true, compression, check);
        if (structured && referencesFit(uvPoints)) {
            auto predicted = predictedChunks(ChunkKind::PointUV, std::span(layout.pointUV), layout.uvWidth,
                                             cornerSpan, sizes, compression, check);
            if (storedBytes(predicted) < storedBytes(uvs)) {
                uvs = std::move(predicted);
                uvKind = predictionParallelogram;
            }
        }
        seamCorners = encode(ChunkKind::SeamCorners, std::span(layout.seamCorners), 1, true, compression, check);
        seamUV = encode(ChunkKind::SeamUV, std::span(layout.seamUV), layout.uvWidth, true, compression, check);
    }

    // Polygon sizes are needed whenever the decoder must know the polygon structure.
    const bool needSizes = structured && (connectivityKind == connectivityTopology ||
                                          positionKind != predictionNone || uvKind != predictionNone);
    std::vector<Chunk> sizeChunks;
    if (needSizes && !uniformSizes(sizes, layout.polygonWidth)) {
        sizeChunks = encode(ChunkKind::PolygonSizes, sizes, 1, false, compression, check, true);
    }

    writer.beginStream("", geometryLayoutStream);
    Bytes header;
    put(header, layout.polygonWidth);
    put(header, layout.positionStep);
    put(header, layout.uvWidth);
    put(header, layout.uvStep);
    put(header, connectivityKind);
    put(header, positionKind);
    put(header, uvKind);
    put(header, needSizes ? static_cast<std::uint32_t>(sizes.size()) : 0u);
    put(header, static_cast<std::uint64_t>(corners.size()));
    writer.write(pack(ChunkKind::Metadata, 1, std::move(header), SecondaryCompression::None));
    writeChunks(writer, orders);
    writeChunks(writer, positions);
    writeChunks(writer, uvs);
    writeChunks(writer, seamCorners);
    writeChunks(writer, seamUV);
    if (connectivityKind == connectivityDelta) writeChunks(writer, connectivity);
    writeChunks(writer, sizeChunks);
    if (connectivityKind == connectivityTopology) writeChunks(writer, connectivity);
}

GeoLayout readGeoLayout(Reader& reader, const Check& check)
{
    auto metadata = reader.read();
    requireLayout(metadata.kind == ChunkKind::Metadata && metadata.count == 1 && metadata.rawSize == 48u);
    const auto bytes = unpack(std::move(metadata));
    std::span<const std::uint8_t> header(bytes);
    GeoLayout layout;
    layout.polygonWidth = get<std::uint32_t>(header);
    layout.positionStep = get<double>(header);
    layout.uvWidth = get<std::uint32_t>(header);
    layout.uvStep = get<double>(header);
    const auto connectivityKind = get<std::uint32_t>(header);
    const auto positionKind = get<std::uint32_t>(header);
    const auto uvKind = get<std::uint32_t>(header);
    const auto polygonCount = get<std::uint32_t>(header);
    const auto cornerCount = get<std::uint64_t>(header);
    requireLayout(layout.polygonWidth > 0 && layout.polygonWidth <= valuesPerChunk &&
                  std::isfinite(layout.positionStep) && layout.positionStep >= 0 &&
                  layout.uvWidth <= 3 && std::isfinite(layout.uvStep) && layout.uvStep >= 0 &&
                  connectivityKind <= connectivityTopology && positionKind <= predictionParallelogram &&
                  uvKind <= predictionParallelogram && cornerCount < none &&
                  (positionKind == predictionNone || connectivityKind != connectivityAbsent) &&
                  (uvKind == predictionNone || connectivityKind != connectivityAbsent) &&
                  ((positionKind == predictionNone && uvKind == predictionNone &&
                    connectivityKind != connectivityTopology) || polygonCount > 0) &&
                  (connectivityKind != connectivityAbsent || cornerCount == 0));

    std::vector<std::uint32_t> positionCodes, uvCodes;
    TopologyStreams topology;
    std::vector<std::uint32_t> sizes;
    auto previousKind = ChunkKind::PointOrder;
    while (reader.more()) {
        if (check) check();
        auto chunk = reader.read();
        const auto kind = chunk.kind;
        requireLayout(kind >= previousKind && kind <= ChunkKind::TopologyNewPoints);
        previousKind = kind;
        switch (kind) {
        case ChunkKind::PointOrder: decode(std::move(chunk), layout.spatialOrder, 1, true); break;
        case ChunkKind::Positions:
            if (positionKind == predictionNone) decode(std::move(chunk), layout.positions, positionWidth, true);
            else decode(std::move(chunk), positionCodes, positionWidth, false);
            break;
        case ChunkKind::PointUV:
            if (uvKind == predictionNone) decode(std::move(chunk), layout.pointUV, layout.uvWidth, true);
            else decode(std::move(chunk), uvCodes, layout.uvWidth, false);
            break;
        case ChunkKind::SeamCorners: decode(std::move(chunk), layout.seamCorners, 1, true); break;
        case ChunkKind::SeamUV: decode(std::move(chunk), layout.seamUV, layout.uvWidth, true); break;
        case ChunkKind::ConnectivityDelta:
            requireLayout(connectivityKind == connectivityDelta);
            decode(std::move(chunk), layout.cornerPoints, 1, true);
            break;
        case ChunkKind::PolygonSizes: decode(std::move(chunk), sizes, 1, false); break;
        case ChunkKind::TopologyStart:
            requireLayout(connectivityKind == connectivityTopology);
            decode(std::move(chunk), topology.start, 1, false);
            break;
        case ChunkKind::TopologySymbols:
            requireLayout(connectivityKind == connectivityTopology);
            decode(std::move(chunk), topology.symbols, 1, false);
            break;
        case ChunkKind::TopologyExplicit:
            requireLayout(connectivityKind == connectivityTopology);
            decode(std::move(chunk), topology.explicitly, 1, false);
            break;
        case ChunkKind::TopologyNewPoints:
            requireLayout(connectivityKind == connectivityTopology);
            decode(std::move(chunk), topology.newPoints, 1, false);
            break;
        default: throw std::runtime_error("Unknown SmallCache experimental chunk type");
        }
    }

    if (connectivityKind == connectivityDelta) requireLayout(layout.cornerPoints.size() == cornerCount);
    // Polygon structure.
    if (polygonCount > 0) {
        if (sizes.empty()) {
            // Uniform polygons: the stream stores no sizes.
            requireLayout(connectivityKind == connectivityTopology
                              ? topology.symbols.size() == std::uint64_t(polygonCount) * ((layout.polygonWidth + 2) / 3)
                              : std::uint64_t(polygonCount) * layout.polygonWidth == cornerCount);
            sizes.assign(polygonCount, layout.polygonWidth);
        }
        requireLayout(sizes.size() == polygonCount);
        std::uint64_t total = 0;
        for (const auto size : sizes) total += size;
        requireLayout(total == cornerCount);
    } else {
        requireLayout(sizes.empty());
    }
    if (connectivityKind == connectivityTopology) {
        requireLayout(layout.cornerPoints.empty());
        walkTopology<false>(sizes, {}, layout.cornerPoints, topology, check);
    }
    requireLayout(layout.cornerPoints.size() == cornerCount);
    if (positionKind != predictionNone) {
        requireLayout(positionCodes.size() % positionWidth == 0);
        const auto points = positionCodes.size() / positionWidth;
        layout.positions.assign(positionCodes.size(), 0);
        requireLayout(std::ranges::all_of(layout.cornerPoints, [&](std::uint32_t p) { return p < points; }));
        predictPoints<false>(layout.cornerPoints, sizes, points, positionWidth, layout.positions,
                             positionCodes, check);
    }
    if (uvKind != predictionNone) {
        requireLayout(layout.uvWidth > 0 && uvCodes.size() % layout.uvWidth == 0);
        const auto points = uvCodes.size() / layout.uvWidth;
        layout.pointUV.assign(uvCodes.size(), 0);
        requireLayout(std::ranges::all_of(layout.cornerPoints, [&](std::uint32_t p) { return p < points; }));
        predictPoints<false>(layout.cornerPoints, sizes, points, layout.uvWidth, layout.pointUV, uvCodes, check);
    }
    if (polygonCount > 0) layout.polygonSizes = std::move(sizes);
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
    } else if (!layout.cornerPoints.empty() && !layout.positions.empty() && positionKind == predictionNone) {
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
