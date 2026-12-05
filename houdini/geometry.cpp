#include "geometry.hpp"

#include <GA/GA_AIFTuple.h>
#include <GA/GA_AttributeDict.h>
#include <GA/GA_ATINumeric.h>
#include <GA/GA_PrimitiveTypes.h>
#include <GA/GA_SaveOptions.h>
#include <GU/GU_Detail.h>
#include <UT/UT_IStream.h>

#include <array>
#include <cmath>
#include <cstring>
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

GA_Range elementRange(const GA_IndexMap& map, std::uint64_t offset, std::size_t count)
{
    return GA_Range(map, static_cast<GA_Index>(offset), static_cast<GA_Index>(offset + count),
                    GA_Range::ordered{});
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
    const auto vertexOrder = nativeVertexOrder(detail);
    std::vector<FloatSource> sources;
    if (!hasCustomPrimitives(detail)) {
        for (std::size_t i = 0; i < owners.size(); ++i) {
            const auto owner = owners[i];
            const auto streamOwner = static_cast<AttributeOwner>(i + 1);
            const auto& map = detail.getIndexMap(owner);
            if (map.indexSize() == 0) continue;
            const auto& dict = detail.getAttributeDict(owner);
            for (auto it = dict.begin(GA_SCOPE_PUBLIC); !it.atEnd(); ++it) {
                const auto* attr = it.attrib();
                const auto* tuple = floatTuple(attr);
                if (!tuple) continue;
                const auto& name = attr->getName();
                const auto width = tuple->getTupleSize(attr);
                if (width <= 0 || width > 4096) continue;
                sources.push_back({
                    {streamOwner, name.toStdString(), static_cast<std::uint32_t>(width),
                     static_cast<std::uint64_t>(map.indexSize())},
                    attributeError(streamOwner, name, width, settings, attributes),
                    [attr, width, &map](std::uint64_t offset, std::span<float> values) {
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
                });
            }
        }
    }
    writeGeometry(path, settings, sources, [&](std::ostream& output) {
        if (sources.empty()) {
            writeNative(detail, output);
            return;
        }
        GU_Detail skeleton;
        if (!skeleton.copy(detail)) throw std::runtime_error("Houdini could not copy the input geometry");
        for (const auto& stream : sources) {
            if (check) check();
            const auto& desc = stream.attribute;
            const auto owner = owners[static_cast<std::size_t>(desc.owner) - 1];
            auto* attr = skeleton.findAttribute(owner, GA_SCOPE_PUBLIC, desc.name.c_str());
            const auto* tuple = floatTuple(attr);
            if (!tuple || !tuple->set(attr, GA_Range(skeleton.getIndexMap(owner)), 0.0f)) {
                throw std::runtime_error("Houdini could not prepare a SmallCache Geo attribute");
            }
        }
        writeNative(skeleton, output);
    }, vertexOrder, check);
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
        const auto* tuple = floatTuple(attr);
        if (!tuple || desc.elements != static_cast<std::uint64_t>(map.indexSize()) ||
            desc.tupleSize != static_cast<std::uint32_t>(tuple->getTupleSize(attr))) {
            throw std::runtime_error("SmallCache Geo attribute does not match Houdini geometry: " + desc.name);
        }
        const auto width = static_cast<int>(desc.tupleSize);
        return [attr, width, &map](std::uint64_t offset, std::span<const float> values) {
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
        };
    }, [&](std::span<const std::uint64_t> order) {
        restoreVertexOrder(detail, order);
    }, check);
}

} // namespace smallcache
