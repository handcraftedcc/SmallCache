#pragma once

#include "container.hpp"
#include <smallcache/geometry.hpp>

namespace smallcache {

void writeGeoLayout(fastvdb::Writer& writer, const GeoLayout& layout,
                    fastvdb::SecondaryCompression compression, const Check& check);
GeoLayout readGeoLayout(fastvdb::Reader& reader, const Check& check);

} // namespace smallcache
