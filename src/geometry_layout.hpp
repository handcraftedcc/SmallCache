#pragma once

#include "container.hpp"
#include <smallcache/geometry.hpp>

namespace smallcache {

void writeGeoLayout(smallcache::Writer& writer, const GeoLayout& layout,
                    smallcache::SecondaryCompression compression, const Check& check);
GeoLayout readGeoLayout(smallcache::Reader& reader, const Check& check);

} // namespace smallcache
