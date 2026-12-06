#pragma once

#include <smallcache/codec.hpp>

namespace smallcache::entropy {

// Context-modelled static rANS coder for the Geo "Rans" secondary codec. See docs/geo_format_spec.md.
// `width` is the integer word width (1, 2, 4 or 8; anything else is treated as 1).
// Returns false (and leaves `output` unspecified) when the result would not be smaller than the input.
bool encode(std::span<const std::uint8_t> input, unsigned width, Bytes& output);

// Throws std::runtime_error on any malformed, truncated or inconsistent input.
Bytes decode(std::span<const std::uint8_t> input, std::size_t rawSize);

} // namespace smallcache::entropy
