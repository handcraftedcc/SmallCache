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

struct GeoAttributes {
    UT_StringHolder pattern;
    std::vector<GeoAttributeOverride> overrides;
};

void saveGeo(const std::filesystem::path& path, const GU_Detail& detail, const GeoSettings& settings,
             const GeoAttributes& attributes, const Check& check = {});
void loadGeo(const std::filesystem::path& path, GU_Detail& detail, const Check& check = {});
void loadExperimentalGeo(const std::filesystem::path& path, GU_Detail& detail, const Check& check = {});

} // namespace smallcache
