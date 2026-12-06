#pragma once

#include <smallcache/geometry.hpp>
#include <UT/UT_StringHolder.h>

class GU_Detail;

namespace smallcache {

struct GeoAttributeOverride {
    std::optional<AttributeOwner> owner;
    UT_StringHolder pattern;
    FloatError error;
};

// Attributes quantized with the attribute error unless the user chooses others: colour, normals,
// texture coordinates, rest positions and velocity all tolerate an absolute error.
inline constexpr const char* defaultQuantizedAttributes = "Cd N uv rest v";

struct GeoAttributes {
    UT_StringHolder pattern{defaultQuantizedAttributes};
    std::vector<GeoAttributeOverride> overrides;
    // Houdini wildcard patterns for attributes of any owner to leave out of the cache entirely,
    // e.g. solver profiling data. Point P is never excluded.
    UT_StringHolder exclude;
};

void saveGeo(const std::filesystem::path& path, const GU_Detail& detail, const GeoSettings& settings,
             const GeoAttributes& attributes, const Check& check = {});
void loadGeo(const std::filesystem::path& path, GU_Detail& detail, const Check& check = {});

} // namespace smallcache
