// Unit tests for the rANS secondary codec.
#include "container.hpp"
#include "entropy.hpp"

#include <filesystem>
#include <utility>
#include <cstdio>
#include <iostream>
#include <random>

using namespace smallcache;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Operation> bool throws(const Operation& operation)
{
    try {
        operation();
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

Bytes roundTrip(const Bytes& input, unsigned width, bool expectCompressed)
{
    Bytes encoded;
    const bool ok = entropy::encode(input, width, encoded);
    if (!ok) {
        require(!expectCompressed, "expected compression");
        return {};
    }
    require(encoded.size() < input.size(), "encoded not smaller");
    const auto decoded = entropy::decode(encoded, input.size());
    require(decoded == input, "round trip mismatch");
    return encoded;
}

Bytes skewed(std::size_t n, unsigned width, std::uint32_t seed)
{
    std::mt19937 rng(seed);
    std::geometric_distribution<int> magnitude(0.15);
    Bytes data(n);
    for (std::size_t i = 0; i + width <= n; i += width) {
        std::uint64_t v = std::uint64_t(magnitude(rng)) * (1 + rng() % 7);
        for (unsigned k = 0; k < width; ++k) data[i + k] = std::uint8_t(v >> (8 * k));
    }
    return data;
}

void unitTests()
{
    for (unsigned width : {0u, 1u, 2u, 4u, 8u, 3u}) {
        for (std::size_t n : {std::size_t{1}, std::size_t{2}, std::size_t{7}, std::size_t{8}, std::size_t{9},
                              std::size_t{1000}, std::size_t{4099}, std::size_t{100001}}) {
            Bytes zero(n, 0), one(n, 0x5A), random(n), sk = skewed(n, width ? width : 1, std::uint32_t(7 + n));
            std::mt19937 rng(1234);
            for (auto& b : random) b = std::uint8_t(rng());
            roundTrip(zero, width, n >= 16);
            roundTrip(one, width, n >= 16);
            roundTrip(sk, width, false);
            roundTrip(random, width, false); // usually stored raw (encode returns false)
        }
    }
    // Large random-skewed input, every width, up to the 16 MiB chunk limit.
    for (unsigned width : {1u, 2u, 4u, 8u}) {
        const auto big = skewed(16u << 20, width, 99);
        const auto encoded = roundTrip(big, width, true);
        std::printf("16 MiB width %u -> %zu bytes\n", width, encoded.size());
    }
    // Corruption: every truncation and a set of random bit flips must throw or decode, never crash.
    const auto sample = skewed(20000, 2, 5);
    Bytes encoded;
    require(entropy::encode(sample, 2, encoded), "sample should compress");
    std::size_t rejectedTruncations = 0;
    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        const Bytes shorter(encoded.begin(), encoded.begin() + cut);
        rejectedTruncations += throws([&] { entropy::decode(shorter, sample.size()); });
    }
    require(rejectedTruncations == encoded.size(), "a truncated stream was accepted");
    require(throws([&] { auto longer = encoded; longer.push_back(0); entropy::decode(longer, sample.size()); }),
            "trailing byte accepted");
    require(throws([&] { entropy::decode(encoded, sample.size() + 2); }), "wrong size accepted");
    std::mt19937 rng(42);
    std::size_t flipsThrown = 0, flips = 4000;
    for (std::size_t k = 0; k < flips; ++k) {
        auto bad = encoded;
        bad[rng() % bad.size()] ^= std::uint8_t(1u << (rng() % 8));
        try {
            const auto out = entropy::decode(bad, sample.size());
            (void)out; // allowed only if the flip landed in a place that still validates
        } catch (const std::runtime_error&) {
            ++flipsThrown;
        }
    }
    std::printf("bit flips rejected: %zu/%zu, truncations rejected: %zu/%zu\n", flipsThrown, flips,
                rejectedTruncations, encoded.size());
    // Random garbage must never crash.
    for (int k = 0; k < 2000; ++k) {
        Bytes junk(1 + rng() % 300);
        for (auto& b : junk) b = std::uint8_t(rng());
        junk[0] = std::uint8_t(rng() % 4);
        try {
            entropy::decode(junk, 1 + rng() % 5000);
        } catch (const std::runtime_error&) {
        }
    }
    // Through pack()/unpack().
    for (auto width : {0u, 1u, 2u, 4u}) {
        const auto data = skewed(50000, width ? width : 1, 3);
        auto chunk = pack(ChunkKind::Native, 10, data, SecondaryCompression::Rans, width);
        require(chunk.codec == SecondaryCompression::Rans || chunk.codec == SecondaryCompression::Zstandard,
                "pack chose raw");
        // unpack verifies checksums; bypass through the codec directly for this check.
        if (chunk.codec == SecondaryCompression::Rans) {
            require(entropy::decode(chunk.data, chunk.rawSize) == data, "pack/rANS mismatch");
        }
    }
    // Container gating: Rans chunks are valid only in Geo containers.
    const auto temp = std::filesystem::temp_directory_path();
    for (const auto& [kind, accepted] : {std::pair{ContainerKind::Geometry, true},
                                         std::pair{ContainerKind::VDB, false}}) {
        const auto path = temp / "entropy_gate_test.smallgeo";
        const auto data = skewed(5000, 1, 11);
        auto chunk = pack(ChunkKind::Native, 1, data, SecondaryCompression::Rans, 1);
        if (chunk.codec != SecondaryCompression::Rans) {
            Bytes coded;
            require(entropy::encode(data, 1, coded), "gate sample should compress");
            chunk.codec = SecondaryCompression::Rans;
            chunk.data = coded;
        }
        {
            Writer writer(path, kind);
            writer.beginStream("", kind == ContainerKind::VDB ? 1 : 0);
            writer.write(chunk);
            writer.finish();
        }
        bool ok = true;
        try {
            Reader reader(path, kind);
            reader.beginStream(reader.streams()[0]);
            auto read = reader.read();
            ok = unpack(std::move(read)) == data;
        } catch (const std::runtime_error&) {
            ok = false;
        }
        std::filesystem::remove(path);
        require(ok == accepted, "Rans container gating wrong");
    }
    std::puts("entropy unit tests passed");
}

} // namespace

int main()
{
    try {
        unitTests();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
