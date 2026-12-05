#pragma once

#include <fastvdb/codec.hpp>

namespace fastvdb {

bool encodeWavelet(Bytes& out, const SpatialBlock& block, std::span<const std::uint16_t> active,
                   float background, double tolerance);
void decodeWavelet(std::span<const std::uint8_t> in, SpatialBlock& block,
                   std::span<const std::uint16_t> active);

bool encodeZfp(Bytes& out, SpatialBlock& block, Codec codec, float parameter);
void decodeZfp(std::span<const std::uint8_t> in, SpatialBlock& block, Codec codec);

} // namespace fastvdb
