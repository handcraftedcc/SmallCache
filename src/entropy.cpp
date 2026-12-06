#include "entropy.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace smallcache::entropy {
namespace {

constexpr unsigned scaleBits = 12;
constexpr std::uint32_t scale = 1u << scaleBits;
constexpr std::uint32_t stateLow = 1u << 16;

enum Mode : std::uint8_t {
    Const = 0,           // plane is one repeated byte
    Raw = 1,             // plane bytes stored verbatim
    Order0 = 2,          // one context
    PrevMagnitude = 3,   // bit length of the previous word
    SumMagnitude = 4,    // bit length of (previous word + the one before)
    PrevByte = 5,        // same plane byte of the previous word
    LowerByte = 6,       // byte of the next lower plane in the current word
    SumLowerNonzero = 7, // SumMagnitude x (lower byte != 0)
    TwoMagnitudes = 8,   // min(bit length of previous word, 15) * 16 + min(bit length of the one before, 15)
    ModeCount = 9
};

constexpr bool needsLower(unsigned mode) { return mode == LowerByte || mode == SumLowerNonzero; }

constexpr unsigned contextCount(unsigned mode, unsigned width)
{
    switch (mode) {
    case Order0: return 1;
    case PrevMagnitude: return 8 * width + 1;
    case SumMagnitude: return 8 * width + 2;
    case PrevByte:
    case LowerByte:
    case TwoMagnitudes: return 256;
    case SumLowerNonzero: return (8 * width + 2) * 2;
    default: return 0;
    }
}

inline unsigned contextOf(unsigned mode, unsigned width, unsigned plane, std::uint64_t prev1,
                          std::uint64_t prev2, std::uint64_t current)
{
    switch (mode) {
    case PrevMagnitude: return unsigned(std::bit_width(prev1));
    case SumMagnitude: return std::min(unsigned(std::bit_width(prev1 + prev2)), 8 * width + 1);
    case TwoMagnitudes:
        return std::min(unsigned(std::bit_width(prev1)), 15u) * 16 + std::min(unsigned(std::bit_width(prev2)), 15u);
    case PrevByte: return unsigned(prev1 >> (8 * plane)) & 255;
    case LowerByte: return unsigned(current >> (8 * (plane - 1))) & 255;
    case SumLowerNonzero:
        return std::min(unsigned(std::bit_width(prev1 + prev2)), 8 * width + 1) * 2 +
               (((current >> (8 * (plane - 1))) & 255) != 0);
    default: return 0;
    }
}

[[noreturn]] void fail() { throw std::runtime_error("Invalid SmallCache rANS chunk"); }

void putVarint(Bytes& out, std::uint32_t value)
{
    while (value >= 128) {
        out.push_back(std::uint8_t(value | 128));
        value >>= 7;
    }
    out.push_back(std::uint8_t(value));
}

const std::array<float, scale + 1>& costTable()
{
    static const auto table = [] {
        std::array<float, scale + 1> t{};
        for (std::uint32_t f = 1; f <= scale; ++f) t[f] = float(scaleBits - std::log2(double(f)));
        return t;
    }();
    return table;
}

// Scales `counts` (256 entries) to sum to `scale`; every present symbol keeps frequency >= 1.
void normalize(const std::uint32_t* counts, std::uint16_t* freq)
{
    std::uint64_t total = 0;
    for (unsigned s = 0; s < 256; ++s) total += counts[s];
    if (!total) {
        std::fill(freq, freq + 256, 0);
        return;
    }
    std::int64_t sum = 0;
    for (unsigned s = 0; s < 256; ++s) {
        freq[s] = counts[s] ? std::uint16_t(std::max<std::uint64_t>(1, std::uint64_t(counts[s]) * scale / total)) : 0;
        sum += freq[s];
    }
    while (sum != scale) {
        unsigned best = 0;
        for (unsigned s = 1; s < 256; ++s) if (freq[s] > freq[best]) best = s;
        if (sum < scale) {
            freq[best] = std::uint16_t(freq[best] + (scale - sum));
            sum = scale;
        } else {
            const auto cut = std::min<std::int64_t>(sum - scale, freq[best] - 1);
            freq[best] = std::uint16_t(freq[best] - cut);
            sum -= cut;
        }
    }
}

void writeTable(Bytes& out, const std::uint16_t* freq)
{
    unsigned last = 256;
    for (unsigned s = 0; s < 256; ++s) if (freq[s]) last = s;
    if (last == 256) {
        out.push_back(0xFF); // unused context
        return;
    }
    unsigned zeros = 0;
    for (unsigned s = 0; s <= last; ++s) {
        const unsigned f = freq[s];
        if (!f) {
            ++zeros;
            continue;
        }
        while (zeros) {
            const unsigned run = std::min(zeros, 255u);
            out.push_back(0);
            out.push_back(std::uint8_t(run));
            zeros -= run;
        }
        if (f < 128) {
            out.push_back(std::uint8_t(f));
        } else {
            out.push_back(std::uint8_t(0x80 | (f >> 8)));
            out.push_back(std::uint8_t(f & 255));
        }
    }
}

struct Candidate {
    unsigned mode = Raw;
    std::size_t cost = ~std::size_t{0};
    std::vector<std::uint16_t> freq, cum;
    std::vector<std::uint8_t> context;
    Bytes tables;
};

} // namespace

bool encode(std::span<const std::uint8_t> input, unsigned width, Bytes& output)
{
    const std::size_t size = input.size();
    if (!size) return false;
    unsigned w = (width == 2 || width == 4 || width == 8) ? width : 1;
    if (size < w) w = 1;
    const std::size_t count = size / w, tail = size % w;

    std::vector<std::uint64_t> words(count);
    std::vector<std::vector<std::uint8_t>> planes(w, std::vector<std::uint8_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t word = 0;
        for (unsigned p = 0; p < w; ++p) {
            const auto b = input[i * w + p];
            planes[p][i] = b;
            word |= std::uint64_t(b) << (8 * p);
        }
        words[i] = word;
    }

    const auto& cost = costTable();
    output.clear();
    output.push_back(std::uint8_t(std::countr_zero(w)));
    std::vector<std::uint32_t> counts;
    Candidate best;
    for (unsigned p = 0; p < w; ++p) {
        const auto& plane = planes[p];
        if (std::all_of(plane.begin(), plane.end(), [&](auto b) { return b == plane[0]; })) {
            output.push_back(Const);
            output.push_back(plane[0]);
            continue;
        }
        best = Candidate{};
        best.cost = 1 + count; // Raw
        for (unsigned mode = Order0; mode < ModeCount; ++mode) {
            if (needsLower(mode) && p == 0) continue;
            const unsigned contexts = contextCount(mode, w);
            std::vector<std::uint8_t> context(count);
            counts.assign(std::size_t(contexts) * 256, 0);
            std::uint64_t prev1 = 0, prev2 = 0;
            for (std::size_t i = 0; i < count; ++i) {
                const std::uint64_t current = words[i] & ((p ? (std::uint64_t{1} << (8 * p)) : 1) - 1);
                const unsigned c = contextOf(mode, w, p, prev1, prev2, current);
                context[i] = std::uint8_t(c);
                ++counts[std::size_t(c) * 256 + plane[i]];
                prev2 = prev1;
                prev1 = words[i];
            }
            std::vector<std::uint16_t> freq(std::size_t(contexts) * 256), cum(std::size_t(contexts) * 256);
            Bytes tables;
            double bits = 0;
            for (unsigned c = 0; c < contexts; ++c) {
                normalize(&counts[std::size_t(c) * 256], &freq[std::size_t(c) * 256]);
                std::uint16_t running = 0;
                for (unsigned s = 0; s < 256; ++s) {
                    const auto idx = std::size_t(c) * 256 + s;
                    cum[idx] = running;
                    running = std::uint16_t(running + freq[idx]);
                    if (counts[idx]) bits += double(counts[idx]) * cost[freq[idx]];
                }
                writeTable(tables, &freq[std::size_t(c) * 256]);
            }
            const std::size_t total = 1 + tables.size() + 5 + 4 + std::size_t(bits / 16 + 1) * 2;
            if (total < best.cost) {
                best.mode = mode;
                best.cost = total;
                best.freq = std::move(freq);
                best.cum = std::move(cum);
                best.context = std::move(context);
                best.tables = std::move(tables);
            }
        }
        if (best.mode == Raw) {
            output.push_back(Raw);
            output.insert(output.end(), plane.begin(), plane.end());
            continue;
        }
        // Encode backwards so the decoder reads forwards.
        std::vector<std::uint16_t> emitted;
        emitted.reserve(count / 4 + 8);
        std::uint32_t x = stateLow;
        for (std::size_t i = count; i-- > 0;) {
            const auto idx = std::size_t(best.context[i]) * 256 + plane[i];
            const std::uint32_t f = best.freq[idx];
            if (std::uint64_t(x) >= (std::uint64_t(f) << 20)) {
                emitted.push_back(std::uint16_t(x & 0xFFFF));
                x >>= 16;
            }
            x = ((x / f) << scaleBits) + (x % f) + best.cum[idx];
        }
        output.push_back(std::uint8_t(best.mode));
        output.insert(output.end(), best.tables.begin(), best.tables.end());
        putVarint(output, std::uint32_t(4 + 2 * emitted.size()));
        for (unsigned k = 0; k < 4; ++k) output.push_back(std::uint8_t(x >> (8 * k)));
        for (std::size_t k = emitted.size(); k-- > 0;) {
            output.push_back(std::uint8_t(emitted[k] & 255));
            output.push_back(std::uint8_t(emitted[k] >> 8));
        }
    }
    output.insert(output.end(), input.end() - tail, input.end());
    return output.size() < size;
}

namespace {

struct Plane {
    unsigned mode = Const;
    std::uint8_t constant = 0;
    const std::uint8_t* raw = nullptr;
    const std::uint8_t* cursor = nullptr;
    const std::uint8_t* end = nullptr;
    std::uint32_t state = stateLow;
    std::vector<std::uint8_t> symbol;       // contexts * scale: slot -> symbol
    std::vector<std::uint32_t> entry;       // contexts * 256: frequency | cumulative << 13
    std::vector<std::uint8_t> used;
};

template<unsigned W> void decodeWords(std::vector<Plane>& planes, std::size_t count, std::uint8_t* out)
{
    unsigned mode[W];
    std::uint32_t state[W];
    const std::uint8_t* cursor[W];
    const std::uint8_t* end[W];
    const std::uint8_t* symbol[W];
    const std::uint32_t* entry[W];
    const std::uint8_t* used[W];
    const std::uint8_t* raw[W];
    std::uint8_t constant[W];
    for (unsigned p = 0; p < W; ++p) {
        const auto& plane = planes[p];
        mode[p] = plane.mode;
        state[p] = plane.state;
        cursor[p] = plane.cursor;
        end[p] = plane.end;
        symbol[p] = plane.symbol.data();
        entry[p] = plane.entry.data();
        used[p] = plane.used.data();
        raw[p] = plane.raw;
        constant[p] = plane.constant;
    }
    std::uint64_t prev1 = 0, prev2 = 0;
    unsigned unusedContext = 0;
    for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t current = 0;
        for (unsigned p = 0; p < W; ++p) {
            std::uint8_t value;
            if (mode[p] == Const) {
                value = constant[p];
            } else if (mode[p] == Raw) {
                value = raw[p][i];
            } else {
                const unsigned c = contextOf(mode[p], W, p, prev1, prev2, current);
                unusedContext |= !used[p][c];
                std::uint32_t x = state[p];
                const unsigned slot = x & (scale - 1);
                value = symbol[p][std::size_t(c) * scale + slot];
                const std::uint32_t e = entry[p][std::size_t(c) * 256 + value];
                x = (e & 0x1FFF) * (x >> scaleBits) + slot - (e >> 13);
                if (x < stateLow) [[unlikely]] {
                    if (cursor[p] + 2 > end[p]) fail();
                    x = (x << 16) | cursor[p][0] | std::uint32_t(cursor[p][1]) << 8;
                    cursor[p] += 2;
                }
                state[p] = x;
            }
            out[i * W + p] = value;
            current |= std::uint64_t(value) << (8 * p);
        }
        prev2 = prev1;
        prev1 = current;
    }
    if (unusedContext) fail();
    for (unsigned p = 0; p < W; ++p) {
        planes[p].state = state[p];
        planes[p].cursor = cursor[p];
    }
}

} // namespace

Bytes decode(std::span<const std::uint8_t> input, std::size_t rawSize)
{
    if (!rawSize || rawSize > (std::size_t{1} << 28) || input.empty()) fail();
    const std::uint8_t* in = input.data();
    const std::uint8_t* const end = in + input.size();
    const auto need = [&](std::size_t n) {
        if (std::size_t(end - in) < n) fail();
    };
    if (*in > 3) fail();
    const unsigned w = 1u << *in++;
    if (rawSize < w) fail();
    const std::size_t count = rawSize / w, tail = rawSize % w;

    std::vector<Plane> planes(w);
    for (unsigned p = 0; p < w; ++p) {
        auto& plane = planes[p];
        need(1);
        plane.mode = *in++;
        if (plane.mode >= ModeCount || (needsLower(plane.mode) && p == 0)) fail();
        if (plane.mode == Const) {
            need(1);
            plane.constant = *in++;
        } else if (plane.mode == Raw) {
            need(count);
            plane.raw = in;
            in += count;
        } else {
            const unsigned contexts = contextCount(plane.mode, w);
            plane.symbol.assign(std::size_t(contexts) * scale, 0);
            plane.entry.assign(std::size_t(contexts) * 256, 0);
            plane.used.assign(contexts, 0);
            for (unsigned c = 0; c < contexts; ++c) {
                need(1);
                if (*in == 0xFF) {
                    ++in;
                    continue;
                }
                plane.used[c] = 1;
                std::uint32_t sum = 0;
                unsigned s = 0;
                std::uint8_t* slots = &plane.symbol[std::size_t(c) * scale];
                std::uint32_t* entries = &plane.entry[std::size_t(c) * 256];
                while (sum != scale) {
                    need(1);
                    const unsigned b = *in++;
                    if (b == 0) {
                        need(1);
                        const unsigned run = *in++;
                        if (!run || s + run > 256) fail();
                        s += run;
                        continue;
                    }
                    unsigned f = b;
                    if (b & 0x80) {
                        need(1);
                        f = ((b & 0x7F) << 8) | *in++;
                        if (f < 128) fail();
                    }
                    if (s >= 256 || sum + f > scale) fail();
                    entries[s] = f | (sum << 13);
                    std::memset(slots + sum, int(s), f);
                    sum += f;
                    ++s;
                }
            }
            // Stream length.
            std::uint32_t length = 0;
            unsigned shift = 0;
            for (;;) {
                need(1);
                const unsigned b = *in++;
                length |= std::uint32_t(b & 127) << shift;
                if (!(b & 128)) break;
                shift += 7;
                if (shift > 28) fail();
            }
            if (length < 4 || (length & 1) || length > std::size_t(end - in)) fail();
            plane.state = std::uint32_t(in[0]) | std::uint32_t(in[1]) << 8 | std::uint32_t(in[2]) << 16 |
                          std::uint32_t(in[3]) << 24;
            if (plane.state < stateLow) fail();
            plane.cursor = in + 4;
            plane.end = in + length;
            in += length;
        }
    }
    need(tail);
    const std::uint8_t* const tailBytes = in;
    in += tail;
    if (in != end) fail();

    Bytes output(rawSize);
    std::uint8_t* out = output.data();
    switch (w) {
    case 1: decodeWords<1>(planes, count, out); break;
    case 2: decodeWords<2>(planes, count, out); break;
    case 4: decodeWords<4>(planes, count, out); break;
    default: decodeWords<8>(planes, count, out); break;
    }
    for (const auto& plane : planes) {
        if (plane.mode >= Order0 && (plane.state != stateLow || plane.cursor != plane.end)) fail();
    }
    if (tail) std::memcpy(out + count * w, tailBytes, tail);
    return output;
}

} // namespace smallcache::entropy
