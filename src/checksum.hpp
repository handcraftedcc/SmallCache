#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace smallcache {

inline constexpr auto crcTables = [] {
    std::array<std::array<std::uint32_t, 256>, 8> tables{};
    for (unsigned i = 0; i < tables[0].size(); ++i) {
        std::uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value >> 1) ^ (0xedb88320u * (value & 1));
        }
        tables[0][i] = value;
    }
    for (unsigned i = 1; i < tables.size(); ++i) {
        for (unsigned j = 0; j < tables[i].size(); ++j) {
            const auto previous = tables[i - 1][j];
            tables[i][j] = (previous >> 8) ^ tables[0][previous & 255];
        }
    }
    return tables;
}();

inline std::uint32_t accumulateChecksum(std::uint32_t crc, std::span<const std::uint8_t> data)
{
    const auto* byte = data.data();
    for (std::size_t remaining = data.size(); remaining >= 8; remaining -= 8, byte += 8) {
        const auto prefix = crc ^ (std::uint32_t(byte[0]) | (std::uint32_t(byte[1]) << 8) |
                                   (std::uint32_t(byte[2]) << 16) | (std::uint32_t(byte[3]) << 24));
        crc = crcTables[7][prefix & 255] ^ crcTables[6][(prefix >> 8) & 255] ^
              crcTables[5][(prefix >> 16) & 255] ^ crcTables[4][prefix >> 24] ^
              crcTables[3][byte[4]] ^ crcTables[2][byte[5]] ^ crcTables[1][byte[6]] ^ crcTables[0][byte[7]];
    }
    for (std::size_t i = 0; i < data.size() % 8; ++i) {
        crc = (crc >> 8) ^ crcTables[0][(crc ^ byte[i]) & 255];
    }
    return crc;
}

} // namespace smallcache
