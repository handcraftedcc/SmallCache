#include <smallcache/geometry.hpp>

#include "binary.hpp"
#include "container.hpp"
#include "geometry_layout.hpp"

#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <ostream>
#include <set>
#include <stdexcept>

namespace smallcache {
namespace {

using smallcache::Bytes;
using smallcache::Chunk;
using smallcache::ChunkKind;
using smallcache::ContainerKind;
using smallcache::Reader;
using smallcache::SecondaryCompression;
using smallcache::Writer;
using smallcache::get;
using smallcache::put;
using smallcache::take;

constexpr std::size_t blockElements = 512;
constexpr std::size_t nativeChunkBytes = 2 * 1024 * 1024;
constexpr std::size_t vertexOrderChunkElements = 65536;
constexpr std::uint8_t vertexOrderStream = 5;
constexpr std::uint32_t maxTupleSize = 4096;
constexpr std::uint8_t rawMode = 32;
constexpr double gridStepFactor = 0.99;

std::size_t elementsPerChunk(std::uint32_t tupleSize)
{
    const auto maxBlocks = (1024 * 1024) / (blockElements * sizeof(float) * tupleSize);
    return blockElements * std::clamp(maxBlocks, std::size_t{1}, std::size_t{16});
}

constexpr std::uint8_t halfRawMode = 35;
constexpr std::uint8_t gridBytesMode = 33;
constexpr std::uint8_t gridBitsMode = 34;
constexpr std::uint8_t halfDeltaMode = 36;
constexpr std::uint8_t floatDeltaMode = 37;
constexpr double maxGridMagnitude = 1073741824.0; // 2^30: keeps ZigZag residuals within 32 bits.

// Per-stream coding context shared by all blocks.
struct FloatCoding {
    bool half = false;       // The attribute stores Float16: decoded values are rounded to fp16.
    double gridStep = 0;     // Predictive grid step, or 0 when the grid modes are not available.
    bool entropy = false;    // The secondary codec entropy-codes bytes (Zstandard).
};

std::uint16_t floatToHalf(float value)
{
    const auto x = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const std::uint32_t magnitude = x & 0x7fffffffu;
    if (magnitude > 0x7f800000u) {
        const auto mantissa = (magnitude >> 13) & 0x3ffu;
        return static_cast<std::uint16_t>(sign | 0x7c00u | (mantissa ? mantissa : 0x200u));
    }
    if (magnitude >= 0x477ff000u) return static_cast<std::uint16_t>(sign | 0x7c00u);
    if (magnitude <= 0x33000000u) return static_cast<std::uint16_t>(sign);
    if (magnitude < 0x38800000u) {
        const auto shift = 126 - (magnitude >> 23);
        const auto mantissa = (magnitude & 0x7fffffu) | 0x800000u;
        auto half = mantissa >> shift;
        const auto remainder = mantissa & ((1u << shift) - 1);
        const auto halfway = 1u << (shift - 1);
        if (remainder > halfway || (remainder == halfway && (half & 1))) ++half;
        return static_cast<std::uint16_t>(sign | half);
    }
    auto half = (magnitude >> 13) - (112u << 10);
    const auto remainder = magnitude & 0x1fffu;
    if (remainder > 0x1000u || (remainder == 0x1000u && (half & 1))) ++half;
    return static_cast<std::uint16_t>(sign | half);
}

float halfToFloat(std::uint16_t half)
{
    const std::uint32_t sign = (std::uint32_t(half) & 0x8000u) << 16;
    const std::uint32_t exponent = (half >> 10) & 0x1fu;
    const std::uint32_t mantissa = half & 0x3ffu;
    if (exponent == 0) {
        const float magnitude = std::ldexp(float(mantissa), -24);
        return std::bit_cast<float>(std::bit_cast<std::uint32_t>(magnitude) | sign);
    }
    if (exponent == 31) return std::bit_cast<float>(sign | 0x7f800000u | (mantissa << 13));
    return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
}

float roundHalf(float value) { return halfToFloat(floatToHalf(value)); }

std::uint64_t zigzag(std::int64_t value)
{
    return (std::uint64_t(value) << 1) ^ std::uint64_t(value >> 63);
}

std::int64_t unzigzag(std::uint64_t value)
{
    return std::int64_t(value >> 1) ^ -std::int64_t(value & 1);
}

void putVarint(Bytes& out, std::uint64_t value)
{
    while (value >= 0x80) {
        put(out, static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    put(out, static_cast<std::uint8_t>(value));
}

std::uint64_t getVarint(std::span<const std::uint8_t>& in)
{
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        const auto byte = get<std::uint8_t>(in);
        value |= std::uint64_t(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return value;
    }
    throw std::runtime_error("Invalid SmallCache Geo varint");
}

unsigned bitWidth(std::uint64_t value) { return unsigned(std::bit_width(value)); }

// Maps a Float32 or Float16 bit pattern to an integer that increases with the value it encodes.
// Negative patterns map to -magnitude - 1, so -0 and +0 stay distinct and the mapping is a bijection.
std::int64_t orderedBits(std::uint64_t bits, bool half)
{
    const auto signBit = half ? std::uint64_t{0x8000} : std::uint64_t{0x80000000};
    const auto magnitude = std::int64_t(bits & (signBit - 1));
    return bits & signBit ? -magnitude - 1 : magnitude;
}

std::uint32_t unorderedBits(std::int64_t ordered, bool half)
{
    const auto signBit = half ? std::int64_t{0x8000} : std::int64_t{0x80000000};
    if (ordered >= signBit || ordered < -signBit) throw std::runtime_error("Invalid SmallCache Geo delta block");
    return ordered < 0 ? std::uint32_t(signBit | (-ordered - 1)) : std::uint32_t(ordered);
}

float reconstruct(float minimum, double range, std::uint32_t code, std::uint32_t levels)
{
    return float(double(minimum) + (double(code) / levels) * range);
}

float gridValue(std::int64_t code, double step) { return float(double(code) * step); }

// Estimated stored size of one byte plane after the secondary codec.
std::size_t planeCost(std::span<const std::uint64_t> values, unsigned plane, bool entropy)
{
    std::array<std::uint32_t, 256> histogram{};
    for (const auto value : values) ++histogram[(value >> (8 * plane)) & 255];
    unsigned distinct = 0;
    for (const auto count : histogram) distinct += count != 0;
    if (distinct <= 1) return 2;
    if (!entropy) return values.size();
    double bits = 0;
    const double total = double(values.size());
    for (const auto count : histogram) {
        if (count) bits -= count * std::log2(count / total);
    }
    return std::size_t(bits / 8 * 1.04) + distinct / 3 + 4;
}

void encodeComponent(Bytes& out, std::span<const float> samples, FloatError error, const FloatCoding& coding)
{
    const auto first = samples.front();
    if (std::ranges::all_of(samples, [first](float x) { return smallcache::sameFloat(x, first); })) {
        put(out, std::uint8_t{0});
        put(out, first);
        return;
    }
    const std::size_t count = samples.size();
    const std::size_t rawBytes = count * (coding.half ? 2 : 4);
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
        const auto finish = [&](float value) { return coding.half ? roundHalf(value) : value; };
        const auto largestLimit = std::max(errorLimit(minimum), errorLimit(maximum));

        // Candidate 1: min/max quantization with the narrowest verified code width.
        Bytes packed;
        std::array<std::uint32_t, blockElements> codes;
        const double needed = largestLimit > 0 ? range / (2 * largestLimit) : INFINITY;
        if (needed <= double((1u << 24) - 1)) {
            unsigned bits = 1;
            while (double((1u << bits) - 1) < needed) ++bits;
            for (; bits <= 24; ++bits) {
                const auto levels = (1u << bits) - 1;
                if (8 + (count * bits + 7) / 8 >= rawBytes) break;
                bool withinTolerance = true;
                for (std::size_t i = 0; i < count; ++i) {
                    const double original = samples[i];
                    codes[i] = std::uint32_t(std::round(((original - minimum) / range) * levels));
                    const double restored = finish(reconstruct(minimum, range, codes[i], levels));
                    if (!(std::abs(restored - original) <= errorLimit(original))) {
                        withinTolerance = false;
                        break;
                    }
                }
                if (!withinTolerance) continue;
                put(packed, static_cast<std::uint8_t>(bits));
                put(packed, minimum);
                put(packed, maximum);
                std::uint64_t pending = 0;
                unsigned held = 0;
                for (const auto code : std::span(codes).first(count)) {
                    pending |= std::uint64_t(code) << held;
                    held += bits;
                    while (held >= 8) {
                        put(packed, static_cast<std::uint8_t>(pending));
                        pending >>= 8;
                        held -= 8;
                    }
                }
                if (held) put(packed, static_cast<std::uint8_t>(pending));
                break;
            }
        }

        // Candidate 2: predictive grid with delta/ZigZag residuals.
        Bytes grid;
        std::size_t gridEstimate = SIZE_MAX;
        if (coding.gridStep > 0 && error.absolute > 0) {
            const double step = coding.gridStep;
            std::array<std::int64_t, blockElements> q;
            bool ok = true;
            for (std::size_t i = 0; i < count && ok; ++i) {
                const double original = samples[i];
                const double target = std::round(original / step);
                if (!(std::abs(target) <= maxGridMagnitude)) { ok = false; break; }
                const auto base = std::int64_t(target);
                const std::array<std::int64_t, 3> choices{base, original / step > target ? base + 1 : base - 1,
                                                          original / step > target ? base - 1 : base + 1};
                ok = false;
                for (unsigned c = 0; c < (coding.half ? 3u : 1u); ++c) {
                    const double restored = finish(gridValue(choices[c], step));
                    if (std::abs(restored - original) <= errorLimit(original)) {
                        q[i] = choices[c];
                        ok = true;
                        break;
                    }
                }
            }
            if (ok) {
                std::array<std::uint64_t, blockElements> residual;
                std::uint64_t largest = 0;
                for (std::size_t i = 1; i < count; ++i) {
                    residual[i - 1] = zigzag(q[i] - q[i - 1]);
                    largest = std::max(largest, residual[i - 1]);
                }
                const auto values = std::span<const std::uint64_t>(residual).first(count - 1);
                const unsigned bits = bitWidth(largest);
                const unsigned planes = (bits + 7) / 8;
                Bytes prefix;
                putVarint(prefix, zigzag(q[0]));
                std::size_t byteEstimate = 2 + prefix.size();
                for (unsigned k = 0; k < planes; ++k) byteEstimate += planeCost(values, k, coding.entropy);
                const std::size_t bitBytes = 2 + prefix.size() + (values.size() * std::max(bits, 1u) + 7) / 8;
                if (byteEstimate <= bitBytes) {
                    gridEstimate = byteEstimate;
                    put(grid, gridBytesMode);
                    put(grid, static_cast<std::uint8_t>(planes));
                    grid.insert(grid.end(), prefix.begin(), prefix.end());
                    for (unsigned k = 0; k < planes; ++k) {
                        for (const auto value : values) put(grid, static_cast<std::uint8_t>(value >> (8 * k)));
                    }
                } else {
                    gridEstimate = bitBytes;
                    const unsigned width = std::max(bits, 1u);
                    put(grid, gridBitsMode);
                    put(grid, static_cast<std::uint8_t>(width));
                    grid.insert(grid.end(), prefix.begin(), prefix.end());
                    std::uint64_t pending = 0;
                    unsigned held = 0;
                    for (const auto value : values) {
                        pending |= value << held;
                        held += width;
                        while (held >= 8) {
                            put(grid, static_cast<std::uint8_t>(pending));
                            pending >>= 8;
                            held -= 8;
                        }
                        // A residual can straddle the 64-bit accumulator only for widths above 56.
                    }
                    if (held) put(grid, static_cast<std::uint8_t>(pending));
                }
            }
        }
        // The grid's entropy-coded estimate is slightly optimistic, so packed codes must clearly win.
        const bool usePacked = !packed.empty() && double(packed.size()) <= double(gridEstimate) * 0.8;
        if (usePacked && packed.size() < rawBytes) {
            out.insert(out.end(), packed.begin(), packed.end());
            return;
        }
        if (!usePacked && !grid.empty() && gridEstimate < rawBytes) {
            out.insert(out.end(), grid.begin(), grid.end());
            return;
        }
    }
    // Lossless: delta-code the bit patterns in sign-ordered form when the residuals look cheaper
    // than the raw byte planes. Smooth fields (velocities, rest positions) usually win.
    {
        const unsigned rawPlanes = coding.half ? 2 : 4;
        std::array<std::uint64_t, blockElements> bits;
        for (std::size_t i = 0; i < count; ++i) {
            bits[i] = coding.half ? floatToHalf(samples[i]) : std::bit_cast<std::uint32_t>(samples[i]);
        }
        std::array<std::uint64_t, blockElements> residual;
        std::uint64_t largest = 0;
        std::int64_t previous = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto ordered = orderedBits(bits[i], coding.half);
            residual[i] = zigzag(ordered - previous);
            largest = std::max(largest, residual[i]);
            previous = ordered;
        }
        const unsigned planes = std::max(1u, (bitWidth(largest) + 7) / 8);
        const auto rawValues = std::span<const std::uint64_t>(bits).first(count);
        const auto deltaValues = std::span<const std::uint64_t>(residual).first(count);
        std::size_t rawCost = 0, deltaCost = 1;
        for (unsigned k = 0; k < rawPlanes; ++k) rawCost += planeCost(rawValues, k, coding.entropy);
        for (unsigned k = 0; k < planes; ++k) deltaCost += planeCost(deltaValues, k, coding.entropy);
        if (deltaCost < rawCost) {
            put(out, coding.half ? halfDeltaMode : floatDeltaMode);
            put(out, static_cast<std::uint8_t>(planes));
            for (unsigned k = 0; k < planes; ++k) {
                for (const auto value : deltaValues) put(out, static_cast<std::uint8_t>(value >> (8 * k)));
            }
            return;
        }
    }
    if (coding.half) {
        put(out, halfRawMode);
        for (unsigned shift = 0; shift < 16; shift += 8) {
            for (float sample : samples) put(out, static_cast<std::uint8_t>(floatToHalf(sample) >> shift));
        }
        return;
    }
    put(out, rawMode);
    // Separate the byte planes of the raw float bits for lossless compression.
    for (unsigned shift = 0; shift < 32; shift += 8) {
        for (float sample : samples) {
            put(out, static_cast<std::uint8_t>(std::bit_cast<std::uint32_t>(sample) >> shift));
        }
    }
}

void decodeComponent(std::span<const std::uint8_t>& in, float* samples, std::size_t count, std::size_t stride,
                     double gridStep)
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
    } else if (mode == halfRawMode) {
        const auto planes = take(in, count * 2);
        for (std::size_t i = 0; i < count; ++i) {
            samples[i * stride] = halfToFloat(std::uint16_t(planes[i] | (planes[i + count] << 8)));
        }
    } else if (mode == halfDeltaMode || mode == floatDeltaMode) {
        const bool half = mode == halfDeltaMode;
        const auto planeCount = get<std::uint8_t>(in);
        if (planeCount < 1 || planeCount > (half ? 3 : 5)) throw std::runtime_error("Invalid SmallCache Geo delta block");
        const auto planes = take(in, count * planeCount);
        std::int64_t current = 0;
        for (std::size_t i = 0; i < count; ++i) {
            std::uint64_t residual = 0;
            for (unsigned k = 0; k < planeCount; ++k) residual |= std::uint64_t(planes[k * count + i]) << (8 * k);
            current += unzigzag(residual);
            const auto bits = unorderedBits(current, half);
            samples[i * stride] = half ? halfToFloat(std::uint16_t(bits)) : std::bit_cast<float>(bits);
        }
    } else if (mode == gridBytesMode || mode == gridBitsMode) {
        if (!(gridStep > 0) || count < 1) throw std::runtime_error("Invalid SmallCache Geo grid block");
        const auto width = get<std::uint8_t>(in);
        std::uint64_t value = getVarint(in);
        auto current = std::uint64_t(unzigzag(value));
        samples[0] = gridValue(std::int64_t(current), gridStep);
        const auto residuals = count - 1;
        if (mode == gridBytesMode) {
            if (width > 4) throw std::runtime_error("Invalid SmallCache Geo grid block");
            const auto planes = take(in, residuals * width);
            for (std::size_t i = 0; i < residuals; ++i) {
                std::uint64_t residual = 0;
                for (unsigned k = 0; k < width; ++k) residual |= std::uint64_t(planes[k * residuals + i]) << (8 * k);
                current += std::uint64_t(unzigzag(residual));
                samples[(i + 1) * stride] = gridValue(std::int64_t(current), gridStep);
            }
        } else {
            if (width < 1 || width > 32) throw std::runtime_error("Invalid SmallCache Geo grid block");
            auto packed = take(in, (residuals * width + 7) / 8);
            std::uint64_t pending = 0;
            unsigned available = 0;
            const std::uint64_t mask = (std::uint64_t{1} << width) - 1;
            for (std::size_t i = 0; i < residuals; ++i) {
                while (available < width) {
                    pending |= std::uint64_t(get<std::uint8_t>(packed)) << available;
                    available += 8;
                }
                current += std::uint64_t(unzigzag(pending & mask));
                samples[(i + 1) * stride] = gridValue(std::int64_t(current), gridStep);
                pending >>= width;
                available -= width;
            }
            if (pending) throw std::runtime_error("Invalid SmallCache Geo float block padding");
        }
    } else {
        if (mode < 1 || mode > 24) {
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

Chunk encodeFloatChunk(std::span<const float> samples, std::uint32_t width, std::uint32_t count, FloatError error,
                       const FloatCoding& coding, SecondaryCompression compression)
{
    std::vector<Bytes> blocks(blocksFor(count));
    tbb::parallel_for(std::size_t{0}, blocks.size(), [&](std::size_t block) {
        auto& data = blocks[block];
        const auto begin = block * blockElements;
        const auto size = std::min(blockElements, count - begin);
        data.reserve((size * sizeof(float) + 1) * width);
        std::array<float, blockElements> component;
        for (std::size_t c = 0; c < width; ++c) {
            for (std::size_t i = 0; i < size; ++i) component[i] = samples[(begin + i) * width + c];
            encodeComponent(data, std::span(component).first(size), error, coding);
        }
    });
    Bytes chunk;
    for (const auto& block : blocks) {
        put(chunk, static_cast<std::uint32_t>(block.size()));
        chunk.insert(chunk.end(), block.begin(), block.end());
    }
    return pack(ChunkKind::FloatTuples, count, std::move(chunk), compression);
}

std::vector<std::span<const std::uint8_t>> splitBlocks(std::span<const std::uint8_t> data, std::uint32_t count)
{
    std::vector<std::span<const std::uint8_t>> blocks(blocksFor(count));
    for (auto& block : blocks) {
        const auto bytes = get<std::uint32_t>(data);
        block = take(data, bytes);
    }
    if (!data.empty()) throw std::runtime_error("Trailing data in SmallCache Geo attribute chunk");
    return blocks;
}

std::vector<float> readFloatChunk(std::span<const std::uint8_t> data, std::uint32_t count,
                                  std::uint32_t width, const FloatCoding& coding)
{
    const auto blocks = splitBlocks(data, count);
    std::vector<float> samples(std::size_t(count) * width);
    tbb::parallel_for(std::size_t{0}, blocks.size(), [&](std::size_t block) {
        auto data = blocks[block];
        const auto begin = block * blockElements;
        const auto size = std::min(blockElements, count - begin);
        auto* output = samples.data() + begin * width;
        for (std::size_t c = 0; c < width; ++c) decodeComponent(data, output + c, size, width, coding.gridStep);
        if (!data.empty()) throw std::runtime_error("Trailing data in SmallCache Geo float block");
        // The attribute holds fp16: hand the sink values that are exactly representable.
        if (coding.half) {
            for (std::size_t i = 0; i < size * width; ++i) output[i] = roundHalf(output[i]);
        }
    });
    return samples;
}

// Integer blocks: mode 0 constant, 1-8 delta + ZigZag with that many byte planes,
// 9-16 value minus block minimum with (mode - 8) byte planes.
unsigned byteWidth(std::uint64_t value) { return std::max(1u, (bitWidth(value) + 7) / 8); }

void encodeIntComponent(Bytes& out, std::span<const std::int64_t> values)
{
    const auto count = values.size();
    if (std::ranges::all_of(values, [&](std::int64_t v) { return v == values.front(); })) {
        put(out, std::uint8_t{0});
        putVarint(out, zigzag(values.front()));
        return;
    }
    std::array<std::uint64_t, blockElements> residual;
    std::uint64_t largest = 0;
    for (std::size_t i = 1; i < count; ++i) {
        residual[i - 1] = zigzag(std::int64_t(std::uint64_t(values[i]) - std::uint64_t(values[i - 1])));
        largest = std::max(largest, residual[i - 1]);
    }
    const auto [minimum, maximum] = std::ranges::minmax(values);
    const auto range = std::uint64_t(maximum) - std::uint64_t(minimum);
    const auto deltaWidth = byteWidth(largest);
    const auto offsetWidth = byteWidth(range);
    if (offsetWidth * count < deltaWidth * (count - 1)) {
        put(out, static_cast<std::uint8_t>(8 + offsetWidth));
        putVarint(out, zigzag(minimum));
        for (unsigned k = 0; k < offsetWidth; ++k) {
            for (const auto v : values) put(out, static_cast<std::uint8_t>((std::uint64_t(v) - std::uint64_t(minimum)) >> (8 * k)));
        }
        return;
    }
    put(out, static_cast<std::uint8_t>(deltaWidth));
    putVarint(out, zigzag(values.front()));
    for (unsigned k = 0; k < deltaWidth; ++k) {
        for (std::size_t i = 0; i + 1 < count; ++i) put(out, static_cast<std::uint8_t>(residual[i] >> (8 * k)));
    }
}

void decodeIntComponent(std::span<const std::uint8_t>& in, std::int64_t* values, std::size_t count, std::size_t stride)
{
    const auto mode = get<std::uint8_t>(in);
    if (mode == 0) {
        const auto value = unzigzag(getVarint(in));
        for (std::size_t i = 0; i < count; ++i) values[i * stride] = value;
    } else if (mode >= 1 && mode <= 8) {
        auto current = std::uint64_t(unzigzag(getVarint(in)));
        values[0] = std::int64_t(current);
        const auto residuals = count - 1;
        const auto planes = take(in, residuals * mode);
        for (std::size_t i = 0; i < residuals; ++i) {
            std::uint64_t residual = 0;
            for (unsigned k = 0; k < mode; ++k) residual |= std::uint64_t(planes[k * residuals + i]) << (8 * k);
            current += std::uint64_t(unzigzag(residual));
            values[(i + 1) * stride] = std::int64_t(current);
        }
    } else if (mode >= 9 && mode <= 16) {
        const auto width = mode - 8u;
        const auto minimum = std::uint64_t(unzigzag(getVarint(in)));
        const auto planes = take(in, count * width);
        for (std::size_t i = 0; i < count; ++i) {
            std::uint64_t offset = 0;
            for (unsigned k = 0; k < width; ++k) offset |= std::uint64_t(planes[k * count + i]) << (8 * k);
            values[i * stride] = std::int64_t(minimum + offset);
        }
    } else {
        throw std::runtime_error("Invalid SmallCache Geo integer block encoding");
    }
}

Chunk encodeIntChunk(std::span<const std::int64_t> values, std::uint32_t width, std::uint32_t count,
                     SecondaryCompression compression)
{
    std::vector<Bytes> blocks(blocksFor(count));
    tbb::parallel_for(std::size_t{0}, blocks.size(), [&](std::size_t block) {
        auto& data = blocks[block];
        const auto begin = block * blockElements;
        const auto size = std::min(blockElements, count - begin);
        std::array<std::int64_t, blockElements> component;
        for (std::size_t c = 0; c < width; ++c) {
            for (std::size_t i = 0; i < size; ++i) component[i] = values[(begin + i) * width + c];
            encodeIntComponent(data, std::span(component).first(size));
        }
    });
    Bytes chunk;
    for (const auto& block : blocks) {
        put(chunk, static_cast<std::uint32_t>(block.size()));
        chunk.insert(chunk.end(), block.begin(), block.end());
    }
    return pack(ChunkKind::IntTuples, count, std::move(chunk), compression);
}

// Reads a stream's chunks in order on the calling thread, encodes and compresses a batch of them
// in parallel, and writes them in order, so the file is identical to a serial save.
template <class T, class Read, class Encode>
void writeChunkedStream(Writer& writer, std::uint64_t elements, std::uint32_t width, int zstdLevel,
                        const Read& read, const Encode& encode, const Check& check)
{
    const auto perChunk = elementsPerChunk(width);
    const auto batch = std::size_t(std::max(4, 2 * tbb::this_task_arena::max_concurrency()));
    std::vector<std::vector<T>> inputs;
    std::vector<std::uint32_t> counts;
    std::vector<Chunk> chunks;
    for (std::uint64_t offset = 0; offset < elements;) {
        inputs.clear();
        counts.clear();
        while (counts.size() < batch && offset < elements) {
            if (check) check();
            const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(perChunk, elements - offset));
            inputs.emplace_back(std::size_t(count) * width);
            read(offset, std::span<T>(inputs.back()));
            counts.push_back(count);
            offset += count;
        }
        chunks.assign(counts.size(), Chunk{});
        tbb::parallel_for(std::size_t{0}, counts.size(), [&](std::size_t i) {
            const smallcache::GeoZstdLevelScope level(zstdLevel);
            chunks[i] = encode(std::span<const T>(inputs[i]), counts[i]);
        });
        for (const auto& chunk : chunks) writer.write(chunk);
    }
}

bool fitsStorage(std::int64_t value, AttributeStorage storage)
{
    switch (storage) {
    case AttributeStorage::Int8: return value >= INT8_MIN && value <= INT8_MAX;
    case AttributeStorage::UInt8: return value >= 0 && value <= UINT8_MAX;
    case AttributeStorage::Int16: return value >= INT16_MIN && value <= INT16_MAX;
    case AttributeStorage::Int32: return value >= INT32_MIN && value <= INT32_MAX;
    default: return true;
    }
}

std::vector<std::int64_t> readIntChunk(std::span<const std::uint8_t> data, std::uint32_t count,
                                       std::uint32_t width, AttributeStorage storage)
{
    const auto blocks = splitBlocks(data, count);
    std::vector<std::int64_t> values(std::size_t(count) * width);
    tbb::parallel_for(std::size_t{0}, blocks.size(), [&](std::size_t block) {
        auto data = blocks[block];
        const auto begin = block * blockElements;
        const auto size = std::min(blockElements, count - begin);
        auto* output = values.data() + begin * width;
        for (std::size_t c = 0; c < width; ++c) decodeIntComponent(data, output + c, size, width);
        if (!data.empty()) throw std::runtime_error("Trailing data in SmallCache Geo integer block");
        for (std::size_t i = 0; i < size * width; ++i) {
            if (!fitsStorage(output[i], storage)) throw std::runtime_error("Invalid SmallCache Geo integer value");
        }
    });
    return values;
}

bool isIntegerStorage(AttributeStorage storage)
{
    return storage != AttributeStorage::Float32 && storage != AttributeStorage::Float16;
}

// Collects Houdini's native serialization in fixed-size chunks and compresses a batch of them in
// parallel. Chunks are written in order, so the file is identical to a serial save.
class NativeOutput final : public std::streambuf {
public:
    NativeOutput(Writer& writer, SecondaryCompression compression, const Check& check)
        : writer(writer), compression(compression), check(check), buffer(nativeChunkBytes),
          zstdLevel(smallcache::geoZstdLevel()),
          batch(std::size_t(std::max(4, tbb::this_task_arena::max_concurrency())))
    {
        reset();
    }

    void finish()
    {
        cut();
        flush();
    }

    bool hasData() const { return written; }

protected:
    int_type overflow(int_type value) override
    {
        cut();
        if (pending.size() >= batch) flush();
        if (!traits_type::eq_int_type(value, traits_type::eof())) {
            *pptr() = traits_type::to_char_type(value);
            pbump(1);
        }
        return traits_type::not_eof(value);
    }

private:
    void reset() { setp(buffer.data(), buffer.data() + buffer.size()); }

    void cut()
    {
        if (pptr() == pbase()) return;
        if (check) check();
        pending.emplace_back(pbase(), pptr());
        reset();
    }

    void flush()
    {
        if (pending.empty()) return;
        std::vector<Chunk> chunks(pending.size());
        tbb::parallel_for(std::size_t{0}, pending.size(), [&](std::size_t i) {
            const smallcache::GeoZstdLevelScope level(zstdLevel);
            const auto size = static_cast<std::uint32_t>(pending[i].size());
            chunks[i] = pack(ChunkKind::Native, size, std::move(pending[i]), compression);
        });
        pending.clear();
        for (const auto& chunk : chunks) writer.write(chunk);
        written = true;
    }

    Writer& writer;
    SecondaryCompression compression;
    const Check& check;
    std::vector<char> buffer;
    int zstdLevel;
    std::size_t batch;
    std::vector<Bytes> pending;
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
    // Position error, then attribute error, in Houdini units. Every tier uses Zstandard: on
    // quantized data LZ4 files are up to twice as large for a similar save time.
    case GeoPreset::Lossless: return {};
    case GeoPreset::High: return {0.0001, 0.0001};
    case GeoPreset::Balanced: return {0.001, 0.001};
    case GeoPreset::Compact: return {0.005, 0.005};
    case GeoPreset::Preview: return {0.02, 0.01};
    case GeoPreset::Draft: return {0.1, 0.05};
    case GeoPreset::Custom: break;
    }
    throw std::invalid_argument("Invalid SmallCache Geo preset");
}

void writeGeometry(const std::filesystem::path& path, const GeoSettings& settings,
                   std::span<const FloatSource> attributes, const NativeSource& native,
                   std::span<const std::uint64_t> vertexOrder, const Check& check, const GeoLayout& layout,
                   std::span<const IntSource> integers)
{
    const smallcache::GeoZstdLevelScope zstdLevel(settings.zstdLevel);
    Writer writer(path, ContainerKind::Geometry);
    std::set<std::pair<AttributeOwner, std::string>> seen;
    const auto beginAttribute = [&](const FloatAttribute& attr, double gridStep) {
        const auto owner = static_cast<std::uint8_t>(attr.owner);
        writer.beginStream(attr.name, owner);
        Bytes descriptor;
        put(descriptor, owner);
        put(descriptor, attr.tupleSize);
        put(descriptor, attr.elements);
        put(descriptor, static_cast<std::uint8_t>(attr.storage));
        put(descriptor, gridStep);
        descriptor.insert(descriptor.end(), attr.name.begin(), attr.name.end());
        writer.write(pack(ChunkKind::Metadata, 1, std::move(descriptor), SecondaryCompression::None));
    };
    for (const auto& source : attributes) {
        const auto& attr = source.attribute;
        if (!validAttribute(attr) || !source.error.isValid() || !seen.emplace(attr.owner, attr.name).second ||
            isIntegerStorage(attr.storage) || attr.storage > AttributeStorage::UInt8) {
            throw std::runtime_error("Invalid SmallCache Geo attribute stream");
        }
        FloatCoding coding;
        coding.half = attr.storage == AttributeStorage::Float16;
        coding.gridStep = source.error.absolute > 0 ? 2 * source.error.absolute * gridStepFactor : 0;
        if (!std::isfinite(coding.gridStep)) coding.gridStep = 0;
        coding.entropy = settings.compression != SecondaryCompression::None &&
            settings.compression != SecondaryCompression::LZ4;
        beginAttribute(attr, coding.gridStep);
        writeChunkedStream<float>(writer, attr.elements, attr.tupleSize, settings.zstdLevel, source.read,
            [&](std::span<const float> samples, std::uint32_t count) {
                return encodeFloatChunk(samples, attr.tupleSize, count, source.error, coding, settings.compression);
            }, check);
    }
    for (const auto& source : integers) {
        const auto& attr = source.attribute;
        if (!validAttribute(attr) || !isIntegerStorage(attr.storage) || attr.storage > AttributeStorage::UInt8 ||
            !seen.emplace(attr.owner, attr.name).second) {
            throw std::runtime_error("Invalid SmallCache Geo attribute stream");
        }
        beginAttribute(attr, 0);
        writeChunkedStream<std::int64_t>(writer, attr.elements, attr.tupleSize, settings.zstdLevel, source.read,
            [&](std::span<const std::int64_t> values, std::uint32_t count) {
                return encodeIntChunk(values, attr.tupleSize, count, settings.compression);
            }, check);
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
                  const GeoLayoutSink& layout, const IntAttributeSink& integer)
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
    if (!streams.empty() && streams.back().components == smallcache::geometryLayoutStream) {
        if (!layout) throw std::runtime_error("SmallCache Geo requires an predictive geometry decoder");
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
            metadata.rawSize != 22u + entry.name.size()) {
            throw std::runtime_error("Invalid SmallCache Geo attribute descriptor");
        }
        const auto descriptor = unpack(std::move(metadata));
        std::span<const std::uint8_t> data(descriptor);
        FloatAttribute attr{static_cast<AttributeOwner>(get<std::uint8_t>(data)), entry.name,
                            get<std::uint32_t>(data), get<std::uint64_t>(data)};
        const auto storage = get<std::uint8_t>(data);
        if (storage > static_cast<std::uint8_t>(AttributeStorage::UInt8)) {
            throw std::runtime_error("Invalid SmallCache Geo attribute storage");
        }
        attr.storage = static_cast<AttributeStorage>(storage);
        const auto gridStep = get<double>(data);
        if (!std::isfinite(gridStep) || gridStep < 0) {
            throw std::runtime_error("Invalid SmallCache Geo grid step");
        }
        if (static_cast<std::uint8_t>(attr.owner) != entry.components || !validAttribute(attr) ||
            !std::ranges::equal(data, entry.name, {}, [](std::uint8_t byte) { return static_cast<char>(byte); }) ||
            !seen.emplace(attr.owner, attr.name).second) {
            throw std::runtime_error("Invalid SmallCache Geo attribute descriptor");
        }
        const bool integral = isIntegerStorage(attr.storage);
        if (integral && !integer) throw std::runtime_error("SmallCache Geo requires an integer attribute decoder");
        FloatSink floatSink;
        IntSink intSink;
        if (integral) intSink = integer(attr); else floatSink = attribute(attr);
        const FloatCoding coding{attr.storage == AttributeStorage::Float16, gridStep, false};
        const auto perChunk = elementsPerChunk(attr.tupleSize);
        std::uint64_t offset = 0;
        while (reader.more()) {
            if (check) check();
            auto chunk = reader.read();
            const auto count = chunk.count;
            if (chunk.kind != (integral ? ChunkKind::IntTuples : ChunkKind::FloatTuples) ||
                count != std::min<std::uint64_t>(perChunk, attr.elements - offset)) {
                throw std::runtime_error("Invalid SmallCache Geo attribute chunk");
            }
            if (integral) {
                intSink(offset, readIntChunk(unpack(std::move(chunk)), count, attr.tupleSize, attr.storage));
            } else {
                floatSink(offset, readFloatChunk(unpack(std::move(chunk)), count, attr.tupleSize, coding));
            }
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
        if (entry.components == smallcache::geometryLayoutStream) {
            streams.push_back({"Predictive layout", entry.end - entry.begin, {}});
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
