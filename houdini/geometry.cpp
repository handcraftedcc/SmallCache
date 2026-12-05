#include "geometry.hpp"

#include <GA/GA_AIFTuple.h>
#include <GA/GA_AttributeDict.h>
#include <GA/GA_ATINumeric.h>
#include <GA/GA_PrimitiveTypes.h>
#include <GA/GA_SaveOptions.h>
#include <GU/GU_Detail.h>
#include <UT/UT_IStream.h>

#include <algorithm>
#include <array>
#include <bit>
#include <type_traits>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace smallcache {
namespace {

constexpr std::array owners{GA_ATTRIB_POINT, GA_ATTRIB_VERTEX, GA_ATTRIB_PRIMITIVE, GA_ATTRIB_DETAIL};

bool hasCustomPrimitives(const GU_Detail& detail)
{
    for (GA_Iterator it(detail.getPrimitiveRange()); !it.atEnd(); ++it) {
        const auto type = detail.getPrimitive(*it)->getTypeId();
        if (type != GA_PRIMPOLY && type != GA_PRIMPOLYSOUP) return true;
    }
    return false;
}

const GA_AIFTuple* floatTuple(const GA_Attribute* attribute)
{
    if (!GA_ATINumeric::isType(attribute)) return nullptr;
    const auto* tuple = attribute->getAIFTuple();
    return tuple && tuple->getStorage(attribute) == GA_STORE_REAL32 ? tuple : nullptr;
}

// Any plain numeric attribute the numeric codec can carry (Float32/Float16 lossy-capable, integers lossless).
const GA_AIFTuple* numericTuple(const GA_Attribute* attribute, AttributeStorage& storage)
{
    if (!attribute || !GA_ATINumeric::isType(attribute)) return nullptr;
    const auto* tuple = attribute->getAIFTuple();
    if (!tuple) return nullptr;
    switch (tuple->getStorage(attribute)) {
    case GA_STORE_REAL32: storage = AttributeStorage::Float32; break;
    case GA_STORE_REAL16: storage = AttributeStorage::Float16; break;
    case GA_STORE_INT8: storage = AttributeStorage::Int8; break;
    case GA_STORE_UINT8: storage = AttributeStorage::UInt8; break;
    case GA_STORE_INT16: storage = AttributeStorage::Int16; break;
    case GA_STORE_INT32: storage = AttributeStorage::Int32; break;
    case GA_STORE_INT64: storage = AttributeStorage::Int64; break;
    default: return nullptr;
    }
    return tuple;
}

// Exact fp16 <-> fp32 bit conversions. narrowHalf expects a value that is exactly representable.
float halfBitsToFloat(std::uint16_t half)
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

std::uint16_t narrowHalf(float value)
{
    const auto x = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const std::uint32_t exponent = (x >> 23) & 0xffu;
    const std::uint32_t mantissa = x & 0x7fffffu;
    if (exponent == 255) {
        const auto payload = mantissa >> 13;
        return static_cast<std::uint16_t>(sign | 0x7c00u | (mantissa && !payload ? 0x200u : payload));
    }
    if (exponent >= 113) return static_cast<std::uint16_t>(sign | ((exponent - 112) << 10) | (mantissa >> 13));
    if (exponent < 102) return static_cast<std::uint16_t>(sign);
    return static_cast<std::uint16_t>(sign | ((mantissa | 0x800000u) >> (126 - exponent)));
}

GA_Range elementRange(const GA_IndexMap& map, std::uint64_t offset, std::size_t count)
{
    return GA_Range(map, static_cast<GA_Index>(offset), static_cast<GA_Index>(offset + count),
                    GA_Range::ordered{});
}

void readFloatRange(const GA_Attribute* attr, const GA_IndexMap& map, int width,
                    std::uint64_t offset, std::span<float> values)
{
    const auto range = elementRange(map, offset, values.size() / width);
    const auto& pages = GA_ATINumeric::cast(attr)->getData().castType<float>();
    GA_Offset begin, end;
    for (GA_Iterator elements(range); elements.blockAdvance(begin, end);) {
        const auto page = GAgetPageNum(begin);
        const auto* data = pages.getPageData(page);
        const auto size = std::size_t(end - begin) * width;
        if (!data) {
            std::ranges::fill(values.first(size), 0.0f);
        } else if (pages.isPageConstant(page)) {
            for (std::size_t i = 0; i < size; i += width) {
                std::memcpy(values.data() + i, data, width * sizeof(float));
            }
        } else {
            std::memcpy(values.data(), data + std::size_t(GAgetPageOff(begin)) * width,
                        size * sizeof(float));
        }
        values = values.subspan(size);
    }
}

void writeFloatRange(GA_Attribute* attr, const GA_IndexMap& map, int width,
                     std::uint64_t offset, std::span<const float> values)
{
    const auto range = elementRange(map, offset, values.size() / width);
    auto& pages = GA_ATINumeric::cast(attr)->getData().castType<float>();
    GA_Offset begin, end;
    for (GA_Iterator elements(range); elements.blockAdvance(begin, end);) {
        // Numeric setters can treat -0 as interchangeable with +0 on constant pages.
        auto* data = pages.hardenPage(GAgetPageNum(begin));
        const auto size = std::size_t(end - begin) * width;
        std::memcpy(data + std::size_t(GAgetPageOff(begin)) * width, values.data(), size * sizeof(float));
        values = values.subspan(size);
    }
}

// Raw page access for any element type T; values is a width-interleaved buffer of T-sized elements.
template <class T>
void readPages(const GA_Attribute* attr, const GA_IndexMap& map, int width, std::uint64_t offset,
               std::size_t tuples, T* values)
{
    static_assert(std::is_trivially_copyable_v<T>);
    const auto range = elementRange(map, offset, tuples);
    const auto& pages = GA_ATINumeric::cast(attr)->getData().castType<T>();
    GA_Offset begin, end;
    for (GA_Iterator elements(range); elements.blockAdvance(begin, end);) {
        const auto page = GAgetPageNum(begin);
        const auto* data = pages.getPageData(page);
        const auto size = std::size_t(end - begin) * width;
        if (!data) {
            std::memset(static_cast<void*>(values), 0, size * sizeof(T));
        } else if (pages.isPageConstant(page)) {
            for (std::size_t i = 0; i < size; i += width) std::memcpy(static_cast<void*>(values + i), data, width * sizeof(T));
        } else {
            std::memcpy(static_cast<void*>(values), data + std::size_t(GAgetPageOff(begin)) * width, size * sizeof(T));
        }
        values += size;
    }
}

template <class T>
void writePages(GA_Attribute* attr, const GA_IndexMap& map, int width, std::uint64_t offset,
                std::size_t tuples, const T* values)
{
    const auto range = elementRange(map, offset, tuples);
    auto& pages = GA_ATINumeric::cast(attr)->getData().castType<T>();
    GA_Offset begin, end;
    for (GA_Iterator elements(range); elements.blockAdvance(begin, end);) {
        auto* data = pages.hardenPage(GAgetPageNum(begin));
        const auto size = std::size_t(end - begin) * width;
        std::memcpy(static_cast<void*>(data + std::size_t(GAgetPageOff(begin)) * width), values, size * sizeof(T));
        values += size;
    }
}

// Float32 and Float16 attributes exchange Float32 values; Float16 uses the raw bits so no
// Houdini rounding or classification is involved (the decoder emits exactly representable values).
void readStreamFloats(const GA_Attribute* attr, const GA_IndexMap& map, int width, AttributeStorage storage,
                      std::uint64_t offset, std::span<float> values)
{
    if (storage == AttributeStorage::Float32) {
        readFloatRange(attr, map, width, offset, values);
        return;
    }
    static_assert(sizeof(fpreal16) == 2);
    std::vector<std::uint16_t> bits(values.size());
    readPages<fpreal16>(attr, map, width, offset, values.size() / width, reinterpret_cast<fpreal16*>(bits.data()));
    std::ranges::transform(bits, values.begin(), halfBitsToFloat);
}

void writeStreamFloats(GA_Attribute* attr, const GA_IndexMap& map, int width, AttributeStorage storage,
                       std::uint64_t offset, std::span<const float> values)
{
    if (storage == AttributeStorage::Float32) {
        writeFloatRange(attr, map, width, offset, values);
        return;
    }
    std::vector<std::uint16_t> bits(values.size());
    std::ranges::transform(values, bits.begin(), narrowHalf);
    writePages<fpreal16>(attr, map, width, offset, values.size() / width, reinterpret_cast<const fpreal16*>(bits.data()));
}

template <class T>
void readIntPages(const GA_Attribute* attr, const GA_IndexMap& map, int width, std::uint64_t offset,
                  std::span<std::int64_t> values)
{
    std::vector<T> raw(values.size());
    readPages<T>(attr, map, width, offset, values.size() / width, raw.data());
    std::ranges::copy(raw, values.begin());
}

template <class T>
void writeIntPages(GA_Attribute* attr, const GA_IndexMap& map, int width, std::uint64_t offset,
                   std::span<const std::int64_t> values)
{
    std::vector<T> raw(values.size());
    std::ranges::transform(values, raw.begin(), [](std::int64_t v) { return static_cast<T>(v); });
    writePages<T>(attr, map, width, offset, values.size() / width, raw.data());
}

void readStreamInts(const GA_Attribute* attr, const GA_IndexMap& map, int width, AttributeStorage storage,
                    std::uint64_t offset, std::span<std::int64_t> values)
{
    switch (storage) {
    case AttributeStorage::Int8: readIntPages<int8>(attr, map, width, offset, values); break;
    case AttributeStorage::UInt8: readIntPages<uint8>(attr, map, width, offset, values); break;
    case AttributeStorage::Int16: readIntPages<int16>(attr, map, width, offset, values); break;
    case AttributeStorage::Int32: readIntPages<int32>(attr, map, width, offset, values); break;
    case AttributeStorage::Int64: readIntPages<int64>(attr, map, width, offset, values); break;
    default: throw std::runtime_error("Unsupported SmallCache Geo integer storage");
    }
}

void writeStreamInts(GA_Attribute* attr, const GA_IndexMap& map, int width, AttributeStorage storage,
                     std::uint64_t offset, std::span<const std::int64_t> values)
{
    switch (storage) {
    case AttributeStorage::Int8: writeIntPages<int8>(attr, map, width, offset, values); break;
    case AttributeStorage::UInt8: writeIntPages<uint8>(attr, map, width, offset, values); break;
    case AttributeStorage::Int16: writeIntPages<int16>(attr, map, width, offset, values); break;
    case AttributeStorage::Int32: writeIntPages<int32>(attr, map, width, offset, values); break;
    case AttributeStorage::Int64: writeIntPages<int64>(attr, map, width, offset, values); break;
    default: throw std::runtime_error("Unsupported SmallCache Geo integer storage");
    }
}

std::vector<std::uint64_t> nativeVertexOrder(const GU_Detail& detail)
{
    const auto& map = detail.getVertexMap();
    const auto count = static_cast<std::size_t>(map.indexSize());
    std::vector<std::uint64_t> order;
    std::size_t index = 0;
    for (GA_Iterator it(detail.getPrimitiveRange()); !it.atEnd(); ++it) {
        const auto* primitive = detail.getPrimitive(*it);
        for (GA_Size corner = 0; corner < primitive->getVertexCount(); ++corner, ++index) {
            if (index >= count) throw std::runtime_error("Cannot preserve the input's vertex numbering");
            const auto offset = primitive->getVertexOffset(corner);
            if (order.empty()) {
                if (offset == map.offsetFromIndex(static_cast<GA_Index>(index))) continue;
                order.reserve(count);
                order.resize(index);
                std::iota(order.begin(), order.end(), std::uint64_t{0});
            }
            const auto original = map.indexFromOffset(offset);
            if (original < 0 || static_cast<std::uint64_t>(original) >= count) {
                throw std::runtime_error("Cannot preserve the input's vertex numbering");
            }
            order.push_back(static_cast<std::uint64_t>(original));
        }
    }
    if (index != count) throw std::runtime_error("Cannot preserve the input's vertex numbering");
    if (!order.empty()) {
        std::vector<bool> seen(count);
        for (const auto original : order) {
            if (seen[original]) throw std::runtime_error("Cannot preserve the input's vertex numbering");
            seen[original] = true;
        }
    }
    return order;
}

void restoreVertexOrder(GU_Detail& detail, std::span<const std::uint64_t> order)
{
    auto& map = detail.getIndexMap(GA_ATTRIB_VERTEX);
    if (order.size() != static_cast<std::size_t>(map.indexSize())) {
        throw std::runtime_error("SmallCache Geo vertex order does not match the geometry");
    }
    std::vector<GA_Offset> offsets(order.size(), GA_INVALID_OFFSET);
    std::size_t index = 0;
    for (GA_Iterator it(detail.getPrimitiveRange()); !it.atEnd(); ++it) {
        const auto* primitive = detail.getPrimitive(*it);
        for (GA_Size corner = 0; corner < primitive->getVertexCount(); ++corner) {
            if (index >= order.size() || order[index] >= offsets.size() ||
                offsets[order[index]] != GA_INVALID_OFFSET) {
                throw std::runtime_error("Invalid SmallCache Geo vertex ordering");
            }
            offsets[order[index++]] = primitive->getVertexOffset(corner);
        }
    }
    if (index != order.size()) throw std::runtime_error("Incomplete SmallCache Geo vertex ordering");
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        const auto current = map.offsetFromIndex(static_cast<GA_Index>(i));
        if (current != offsets[i] && !map.swapOrderByOffset(current, offsets[i])) {
            throw std::runtime_error("Houdini could not restore SmallCache Geo vertex numbering");
        }
    }
    // Move vertex data and primitive references to match the restored index map.
    UT_Options options;
    options.setOptionB(UTmakeUnsafeRef("force"), true);
    detail.defragment(GA_ATTRIB_VERTEX, &options);
}

void writeNative(const GU_Detail& detail, std::ostream& output)
{
    GA_SaveOptions options;
    options.setExtension(UT_StringHolder(".bgeo"));
    options.setSaveInfo(false);
    // The containing stream is forward-only. Embed packed payloads inline.
    options.setSkipSaveIndex(true);
    options.setIgnoreAttribScope(true);
    if (!detail.save(output, true, &options)) {
        throw std::runtime_error("Houdini could not serialize the input geometry");
    }
}

FloatError attributeError(AttributeOwner owner, const UT_StringHolder& name, int width,
                          const GeoSettings& settings, const GeoAttributes& attributes)
{
    if (owner == AttributeOwner::Point && name == "P") {
        return {settings.positionError / std::sqrt(double(width))};
    }
    if (name == "id") return {};
    for (const auto& rule : attributes.overrides) {
        if ((!rule.owner || *rule.owner == owner) && rule.pattern.isstring() &&
            name.multiMatch(rule.pattern.c_str())) {
            return rule.error;
        }
    }
    if (attributes.pattern.isstring() && name.multiMatch(attributes.pattern.c_str())) {
        return {settings.attributeError};
    }
    return {};
}

bool canStoreConnectivity(const GU_Detail& detail)
{
    if (detail.getNumVertices() == 0 || !detail.edgeGroups().isEmpty()) return false;
    for (GA_Iterator it(detail.getPrimitiveRange()); !it.atEnd(); ++it) {
        if (detail.getPrimitive(*it)->getTypeId() != GA_PRIMPOLY) return false;
    }
    return true;
}

void collectConnectivity(const GU_Detail& detail, GeoLayout& layout, bool orderedVertices)
{
    if (!canStoreConnectivity(detail)) return;
    const auto& points = detail.getPointMap();
    const auto& vertices = detail.getVertexMap();
    const auto pointCount = static_cast<std::uint64_t>(points.indexSize());
    const auto vertexCount = static_cast<std::uint64_t>(vertices.indexSize());
    if (pointCount > UINT32_MAX || vertexCount > UINT32_MAX) return;
    layout.cornerPoints.resize(static_cast<std::size_t>(vertexCount));
    for (std::size_t i = 0; i < layout.cornerPoints.size(); ++i) {
        const auto offset = vertices.offsetFromIndex(static_cast<GA_Index>(i));
        const auto point = points.indexFromOffset(detail.vertexPoint(offset));
        if (point < 0 || static_cast<std::uint64_t>(point) >= pointCount) {
            throw std::runtime_error("Invalid point reference in SmallCache geometry");
        }
        layout.cornerPoints[i] = static_cast<std::uint32_t>(point);
    }
    if (!orderedVertices) return;
    const auto primitives = detail.getPrimitiveRange();
    layout.polygonSizes.reserve(static_cast<std::size_t>(detail.getNumPrimitives()));
    std::uint64_t total = 0;
    for (auto it = primitives.begin(); !it.atEnd(); ++it) {
        const auto count = detail.getPrimitive(*it)->getVertexCount();
        if (count < 0 || count > UINT32_MAX) {
            layout.polygonSizes.clear();
            return;
        }
        layout.polygonSizes.push_back(static_cast<std::uint32_t>(count));
        total += static_cast<std::uint64_t>(count);
    }
    // Global vertex numbering follows primitive traversal here, so the sizes cover every corner.
    if (total != vertexCount || layout.polygonSizes.empty()) {
        layout.polygonSizes.clear();
        return;
    }
    const auto width = layout.polygonSizes.front();
    if (width <= 1 || width > 65536) return;
    for (const auto size : layout.polygonSizes) {
        if (size != width) return;
    }
    layout.polygonWidth = width;
}

std::vector<std::int32_t> quantizeTuples(const GA_Attribute* attr, const GA_IndexMap& map,
                                         int width, double step, double tolerance, const Check& check)
{
    if (!(step > 0) || !std::isfinite(step)) return {};
    const auto count = static_cast<std::size_t>(map.indexSize()) * width;
    std::vector<std::int32_t> codes(count);
    constexpr std::size_t tuplesPerBlock = 8192;
    std::vector<float> values(tuplesPerBlock * width);
    for (std::size_t offset = 0; offset < count; offset += values.size()) {
        if (check) check();
        const auto samples = std::span(values).first(std::min(values.size(), count - offset));
        readFloatRange(attr, map, width, offset / width, samples);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const auto v = samples[i];
            const auto q = std::round(double(v) / step);
            if (!std::isfinite(q) || q < INT32_MIN || q > INT32_MAX || (v == 0.0f && std::signbit(v))) return {};
            const auto reconstructed = q * step;
            if (std::abs(reconstructed) > std::numeric_limits<float>::max() ||
                std::abs(double(static_cast<float>(reconstructed)) - v) > tolerance) return {};
            codes[offset + i] = static_cast<std::int32_t>(q);
        }
    }
    return codes;
}

std::uint64_t mortonComponent(std::uint64_t bits)
{
    bits = (bits | bits << 32) & 0x1f00000000ffffull;
    bits = (bits | bits << 16) & 0x1f0000ff0000ffull;
    bits = (bits | bits << 8) & 0x100f00f00f00f00full;
    bits = (bits | bits << 4) & 0x10c30c30c30c30c3ull;
    return (bits | bits << 2) & 0x1249249249249249ull;
}

std::vector<std::uint32_t> spatialPointOrder(std::span<const std::int32_t> positions)
{
    const auto count = positions.size() / 3;
    std::array lower{positions[0], positions[1], positions[2]};
    auto upper = lower;
    for (std::size_t i = 0; i < positions.size(); ++i) {
        lower[i % 3] = std::min(lower[i % 3], positions[i]);
        upper[i % 3] = std::max(upper[i % 3], positions[i]);
    }
    std::vector<std::uint64_t> keys(count);
    for (std::size_t i = 0; i < count; ++i) {
        for (unsigned c = 0; c < 3; ++c) {
            const auto range = std::uint64_t(std::int64_t(upper[c]) - lower[c]);
            const auto coordinate = std::uint64_t(std::int64_t(positions[i * 3 + c]) - lower[c]);
            if (range != 0) keys[i] |= mortonComponent((coordinate * 0x1fffffull) / range) << c;
        }
    }
    std::vector<std::uint32_t> order(count);
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::sort(order, [&](std::uint32_t a, std::uint32_t b) {
        return keys[a] == keys[b] ? a < b : keys[a] < keys[b];
    });
    if (std::ranges::is_sorted(order)) order.clear();
    return order;
}

void collectSharedUVs(const GU_Detail& detail, const GeoSettings& settings,
                      const GeoAttributes& attributes, GeoLayout& layout, const Check& check)
{
    if (layout.cornerPoints.empty()) return;
    const auto* attribute = detail.findVertexAttribute("uv");
    const auto* tuple = floatTuple(attribute);
    if (!tuple) return;
    const auto width = tuple->getTupleSize(attribute);
    if (width < 2 || width > 3) return;
    const auto error = attributeError(AttributeOwner::Vertex, attribute->getName(), width, settings, attributes);
    if (error.absolute <= 0 || error.relative != 0) return;
    const auto step = error.absolute * 1.98;
    const auto codes = quantizeTuples(attribute, detail.getVertexMap(), width, step, error.absolute, check);
    if (codes.empty()) return;
    const auto pointCount = static_cast<std::size_t>(detail.getNumPoints());
    if (pointCount >= layout.cornerPoints.size()) return;
    std::vector<std::int32_t> palette(pointCount * width);
    std::vector<std::uint8_t> seen(pointCount);
    for (std::size_t i = 0; i < layout.cornerPoints.size(); ++i) {
        const auto point = layout.cornerPoints[i];
        const auto* tupleCodes = codes.data() + i * width;
        auto* value = palette.data() + std::size_t(point) * width;
        if (!seen[point]) {
            std::copy_n(tupleCodes, width, value);
            seen[point] = 1;
        } else if (!std::equal(tupleCodes, tupleCodes + width, value)) {
            layout.seamCorners.push_back(static_cast<std::uint32_t>(i));
            layout.seamUV.insert(layout.seamUV.end(), tupleCodes, tupleCodes + width);
        }
    }
    if (palette.size() + layout.seamCorners.size() + layout.seamUV.size() >= codes.size()) {
        layout.seamCorners.clear();
        layout.seamUV.clear();
        return;
    }
    layout.pointUV = std::move(palette);
    layout.uvWidth = static_cast<std::uint32_t>(width);
    layout.uvStep = step;
}

GeoLayout experimentalLayout(const GU_Detail& detail, const GeoSettings& settings,
                             const GeoAttributes& attributes, bool orderedVertices, const Check& check)
{
    GeoLayout layout;
    if (check) check();
    collectConnectivity(detail, layout, orderedVertices);
    const auto* position = detail.findPointAttribute("P");
    const auto* tuple = floatTuple(position);
    if (tuple && tuple->getTupleSize(position) == 3 && static_cast<std::uint64_t>(detail.getNumPoints()) <= UINT32_MAX) {
        layout.positions = quantizeTuples(position, detail.getPointMap(), 3, settings.positionError,
                                          settings.positionError / std::sqrt(3.0), check);
        if (!layout.positions.empty()) {
            layout.positionStep = settings.positionError;
            if (detail.getNumPrimitives() == 0 && layout.positions.size() >= 3 * 128) {
                layout.spatialOrder = spatialPointOrder(layout.positions);
            }
        }
    }
    collectSharedUVs(detail, settings, attributes, layout, check);
    return layout;
}

void zeroFloatAttribute(GU_Detail& detail, GA_AttributeOwner owner, const char* name)
{
    auto* attr = detail.findAttribute(owner, GA_SCOPE_PUBLIC, name);
    AttributeStorage storage;
    const auto* tuple = numericTuple(attr, storage);
    if (!tuple || !tuple->set(attr, GA_Range(detail.getIndexMap(owner)), 0.0f)) {
        throw std::runtime_error("Houdini could not prepare a SmallCache Geo attribute");
    }
}

float decodedValue(std::int32_t code, double step)
{
    const auto value = double(code) * step;
    if (std::abs(value) > std::numeric_limits<float>::max()) {
        throw std::runtime_error("Invalid SmallCache experimental floating-point value");
    }
    return static_cast<float>(value);
}

void restoreLayout(GU_Detail& detail, const GeoLayout& layout)
{
    const auto& points = detail.getPointMap();
    const auto& vertices = detail.getVertexMap();
    const auto pointCount = static_cast<std::size_t>(points.indexSize());
    const auto cornerCount = static_cast<std::size_t>(vertices.indexSize());
    if (!layout.cornerPoints.empty()) {
        if (layout.cornerPoints.size() != cornerCount || !canStoreConnectivity(detail)) {
            throw std::runtime_error("SmallCache experimental connectivity does not match the geometry");
        }
        if (!layout.polygonSizes.empty()) {
            std::size_t index = 0;
            for (GA_Iterator it(detail.getPrimitiveRange()); !it.atEnd(); ++it, ++index) {
                if (index >= layout.polygonSizes.size() ||
                    detail.getPrimitive(*it)->getVertexCount() != static_cast<GA_Size>(layout.polygonSizes[index])) {
                    throw std::runtime_error("SmallCache experimental polygon sizes do not match the geometry");
                }
            }
            if (index != layout.polygonSizes.size()) {
                throw std::runtime_error("SmallCache experimental polygon sizes do not match the geometry");
            }
        }
        for (std::size_t i = 0; i < cornerCount; ++i) {
            const auto point = layout.cornerPoints[i];
            if (point >= pointCount) throw std::runtime_error("Invalid SmallCache experimental point index");
            detail.setVertexPoint(vertices.offsetFromIndex(static_cast<GA_Index>(i)),
                                  points.offsetFromIndex(static_cast<GA_Index>(point)));
        }
    }
    if (!layout.positions.empty()) {
        auto* position = detail.findPointAttribute("P");
        const auto* tuple = floatTuple(position);
        if (!tuple || tuple->getTupleSize(position) != 3 || layout.positions.size() != pointCount * 3) {
            throw std::runtime_error("SmallCache experimental positions do not match the geometry");
        }
        std::vector<float> values(layout.positions.size());
        std::ranges::transform(layout.positions, values.begin(),
                               [&](std::int32_t code) { return decodedValue(code, layout.positionStep); });
        writeFloatRange(position, points, 3, 0, values);
    }
    if (!layout.pointUV.empty()) {
        auto* attr = detail.findVertexAttribute("uv");
        const auto* tuple = floatTuple(attr);
        const auto width = layout.uvWidth;
        if (!tuple || tuple->getTupleSize(attr) != static_cast<int>(width) ||
            layout.pointUV.size() != pointCount * width || layout.cornerPoints.size() != cornerCount) {
            throw std::runtime_error("SmallCache experimental UVs do not match the geometry");
        }
        std::vector<float> palette(layout.pointUV.size());
        std::ranges::transform(layout.pointUV, palette.begin(),
                               [&](std::int32_t code) { return decodedValue(code, layout.uvStep); });
        std::vector<float> values(cornerCount * width);
        for (std::size_t i = 0; i < cornerCount; ++i) {
            std::copy_n(palette.data() + std::size_t(layout.cornerPoints[i]) * width, width,
                        values.data() + i * width);
        }
        for (std::size_t i = 0; i < layout.seamCorners.size(); ++i) {
            const auto corner = layout.seamCorners[i];
            if (corner >= cornerCount || (i != 0 && corner <= layout.seamCorners[i - 1])) {
                throw std::runtime_error("Invalid SmallCache experimental UV seam");
            }
            for (std::size_t c = 0; c < width; ++c) {
                values[std::size_t(corner) * width + c] = decodedValue(layout.seamUV[i * width + c], layout.uvStep);
            }
        }
        writeFloatRange(attr, vertices, static_cast<int>(width), 0, values);
    }
}

} // namespace

void saveGeo(const std::filesystem::path& path, const GU_Detail& detail, const GeoSettings& settings,
             const GeoAttributes& attributes, const Check& check)
{
    if (!std::isfinite(settings.positionError) || settings.positionError < 0 ||
        !std::isfinite(settings.attributeError) || settings.attributeError < 0) {
        throw std::invalid_argument("SmallCache Geo error limits must be finite and nonnegative");
    }
    for (const auto& rule : attributes.overrides) {
        if (!rule.error.isValid()) {
            throw std::invalid_argument("Attribute overrides require a finite, nonnegative absolute error "
                                        "or a relative error between 0 and 100 percent");
        }
    }
    if (attributes.exclude.isstring()) {
        std::vector<std::pair<GA_AttributeOwner, UT_StringHolder>> excluded;
        for (const auto owner : owners) {
            const auto& dict = detail.getAttributeDict(owner);
            for (auto it = dict.begin(GA_SCOPE_PUBLIC); !it.atEnd(); ++it) {
                const auto& name = it.attrib()->getName();
                if (owner == GA_ATTRIB_POINT && name == "P") continue;
                if (name.multiMatch(attributes.exclude.c_str())) excluded.emplace_back(owner, name);
            }
        }
        auto remaining = attributes;
        remaining.exclude.clear();
        if (excluded.empty()) return saveGeo(path, detail, settings, remaining, check);
        GU_Detail trimmed;
        if (!trimmed.copy(detail)) throw std::runtime_error("Houdini could not copy the input geometry");
        for (const auto& [owner, name] : excluded) trimmed.destroyAttribute(owner, GA_SCOPE_PUBLIC, name);
        return saveGeo(path, trimmed, settings, remaining, check);
    }
    const auto vertexOrder = nativeVertexOrder(detail);
    const bool numeric = !hasCustomPrimitives(detail);
    const auto layout = settings.experimental && numeric
        ? experimentalLayout(detail, settings, attributes, vertexOrder.empty(), check) : GeoLayout{};
    std::vector<FloatSource> sources;
    std::vector<IntSource> integers;
    if (numeric) {
        for (std::size_t i = 0; i < owners.size(); ++i) {
            const auto owner = owners[i];
            const auto streamOwner = static_cast<AttributeOwner>(i + 1);
            const auto& map = detail.getIndexMap(owner);
            if (map.indexSize() == 0) continue;
            const auto& dict = detail.getAttributeDict(owner);
            for (auto it = dict.begin(GA_SCOPE_PUBLIC); !it.atEnd(); ++it) {
                const auto* attr = it.attrib();
                AttributeStorage storage;
                const auto* tuple = numericTuple(attr, storage);
                if (!tuple) continue;
                const auto& name = attr->getName();
                if ((owner == GA_ATTRIB_POINT && name == "P" && !layout.positions.empty()) ||
                    (owner == GA_ATTRIB_VERTEX && name == "uv" && !layout.pointUV.empty())) continue;
                const auto width = tuple->getTupleSize(attr);
                if (width <= 0 || width > 4096) continue;
                const FloatAttribute desc{streamOwner, name.toStdString(), static_cast<std::uint32_t>(width),
                                          static_cast<std::uint64_t>(map.indexSize()), storage};
                if (storage == AttributeStorage::Float32 || storage == AttributeStorage::Float16) {
                    sources.push_back({
                        desc, attributeError(streamOwner, name, width, settings, attributes),
                        [attr, width, storage, &map](std::uint64_t offset, std::span<float> values) {
                            readStreamFloats(attr, map, width, storage, offset, values);
                        }
                    });
                } else {
                    integers.push_back({
                        desc, [attr, width, storage, &map](std::uint64_t offset, std::span<std::int64_t> values) {
                            readStreamInts(attr, map, width, storage, offset, values);
                        }
                    });
                }
            }
        }
    }
    writeGeometry(path, settings, sources, [&](std::ostream& output) {
        if (sources.empty() && integers.empty() && layout.empty()) {
            writeNative(detail, output);
            return;
        }
        GU_Detail skeleton;
        if (!skeleton.copy(detail)) throw std::runtime_error("Houdini could not copy the input geometry");
        for (const auto& stream : sources) {
            if (check) check();
            const auto& desc = stream.attribute;
            const auto owner = owners[static_cast<std::size_t>(desc.owner) - 1];
            zeroFloatAttribute(skeleton, owner, desc.name.c_str());
        }
        for (const auto& stream : integers) {
            if (check) check();
            const auto& desc = stream.attribute;
            zeroFloatAttribute(skeleton, owners[static_cast<std::size_t>(desc.owner) - 1], desc.name.c_str());
        }
        if (!layout.positions.empty()) zeroFloatAttribute(skeleton, GA_ATTRIB_POINT, "P");
        if (!layout.pointUV.empty()) zeroFloatAttribute(skeleton, GA_ATTRIB_VERTEX, "uv");
        if (!layout.cornerPoints.empty()) {
            const auto point = skeleton.getPointMap().offsetFromIndex(GA_Index{0});
            for (GA_Iterator it(skeleton.getVertexRange()); !it.atEnd(); ++it) skeleton.setVertexPoint(*it, point);
        }
        writeNative(skeleton, output);
    }, vertexOrder, check, layout, integers);
}

void loadGeo(const std::filesystem::path& path, GU_Detail& detail, const Check& check)
{
    readGeometry(path, [&](std::span<const std::uint8_t> payload) {
        UT_IStream input(reinterpret_cast<const char*>(payload.data()), payload.size(), UT_ISTREAM_BINARY);
        if (!detail.load(input)) throw std::runtime_error("Houdini could not restore the SmallCache Geo payload");
    }, [&](const FloatAttribute& desc) -> FloatSink {
        const auto owner = owners[static_cast<std::size_t>(desc.owner) - 1];
        const auto& map = detail.getIndexMap(owner);
        auto* attr = detail.findAttribute(owner, GA_SCOPE_PUBLIC, desc.name.c_str());
        AttributeStorage storage;
        const auto* tuple = numericTuple(attr, storage);
        if (!tuple || storage != desc.storage || desc.elements != static_cast<std::uint64_t>(map.indexSize()) ||
            desc.tupleSize != static_cast<std::uint32_t>(tuple->getTupleSize(attr))) {
            throw std::runtime_error("SmallCache Geo attribute does not match Houdini geometry: " + desc.name);
        }
        const auto width = static_cast<int>(desc.tupleSize);
        return [attr, width, storage, &map](std::uint64_t offset, std::span<const float> values) {
            writeStreamFloats(attr, map, width, storage, offset, values);
        };
    }, [&](std::span<const std::uint64_t> order) {
        restoreVertexOrder(detail, order);
    }, check, [&](const GeoLayout& layout) {
        restoreLayout(detail, layout);
    }, [&](const FloatAttribute& desc) -> IntSink {
        const auto owner = owners[static_cast<std::size_t>(desc.owner) - 1];
        const auto& map = detail.getIndexMap(owner);
        auto* attr = detail.findAttribute(owner, GA_SCOPE_PUBLIC, desc.name.c_str());
        AttributeStorage storage;
        const auto* tuple = numericTuple(attr, storage);
        if (!tuple || storage != desc.storage || desc.elements != static_cast<std::uint64_t>(map.indexSize()) ||
            desc.tupleSize != static_cast<std::uint32_t>(tuple->getTupleSize(attr))) {
            throw std::runtime_error("SmallCache Geo attribute does not match Houdini geometry: " + desc.name);
        }
        const auto width = static_cast<int>(desc.tupleSize);
        return [attr, width, storage, &map](std::uint64_t offset, std::span<const std::int64_t> values) {
            writeStreamInts(attr, map, width, storage, offset, values);
        };
    });
}

} // namespace smallcache
