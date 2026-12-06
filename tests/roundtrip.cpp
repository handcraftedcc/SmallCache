#include <smallcache/openvdb.hpp>

#include <bit>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <numeric>

namespace {

using namespace smallcache;
namespace fs = std::filesystem;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Operation> void requireFailure(const Operation& operation, const char* message)
{
    try {
        operation();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error(message);
}

void checkCodec()
{
    const std::array<float, 12> values{-100, 0, 3, 400, 9, 2, 3, 50, 34, 0, -1, 190};
    const std::array modes{Precision::Q4, Precision::Q8, Precision::Q16,
                           Precision::Raw, Precision::Adaptive};
    for (const auto mode : modes) {
        Bytes bytes;
        encodeComponent(bytes, values, 3, {mode, 0.003f, 0});
        std::span<const std::uint8_t> input(bytes);
        std::array<float, values.size()> decoded;
        decodeComponent(input, decoded, 3);
        require(input.empty() && decoded[1] == 0 && decoded[2] == 3,
                "Exact zero and background were not preserved");
        const double error = mode == Precision::Q4 ? 500.0 / 26
            : mode == Precision::Q8 ? 500.0 / 506
            : mode == Precision::Q16 ? 500.0 / 131066 : 0;
        for (std::size_t i = 0; i < values.size(); ++i) {
            require(std::abs(double(values[i]) - decoded[i]) <= error + 1e-5, "Quantization error exceeded bound");
        }
    }
    const float maximum = std::numeric_limits<float>::max();
    const std::array<float, 10> extreme{-maximum, maximum, 0, -3, 1000, 10, 5, 7, 8, 11};
    Bytes encoded;
    encodeComponent(encoded, extreme, 0, {Precision::Q8, 0, 0});
    std::span<const std::uint8_t> input(encoded);
    std::array<float, extreme.size()> decoded;
    decodeComponent(input, decoded, 0);
    require(decoded[0] == -maximum && decoded[1] == maximum && decoded[2] == 0,
            "Quantization overflowed finite float32 endpoints");

    const std::array special{std::bit_cast<float>(0x7fc00123u), -0.0f, std::numeric_limits<float>::infinity()};
    encoded.clear();
    encodeComponent(encoded, special, 0, {});
    input = encoded;
    std::array<float, special.size()> exact;
    decodeComponent(input, exact, 0);
    for (unsigned i = 0; i < exact.size(); ++i) {
        require(std::bit_cast<std::uint32_t>(exact[i]) == std::bit_cast<std::uint32_t>(special[i]),
                "Nonfinite values or signed zero lost bits");
    }
}

void checkSpatialCodec()
{
    SpatialBlock block;
    std::array<std::uint16_t, leafSize> active;
    std::iota(active.begin(), active.end(), std::uint16_t{0});
    for (unsigned i = 0; i < block.size(); ++i) {
        const auto x = i / 64;
        const auto y = (i / 8) % 8;
        const auto z = i % 8;
        block[i] = -13.0f + x * 2.0f + y * 0.5f + z * 0.125f;
    }
    block[0] = -0.0f;
    block[1] = 0.0f;
    block[2] = 13.0f;
    for (const auto mode : {Codec::ZfpRate, Codec::ZfpAccuracy, Codec::Wavelet}) {
        Quality quality;
        quality.codec = mode;
        quality.zfpRate = 16;
        quality.zfpAccuracy = 0.002f;
        quality.absoluteError = 0.01f;
        quality.relativeError = 0;
        Bytes bytes;
        encodeSpatialComponent(bytes, block, active, 13, quality);
        require(!bytes.empty() && isSpatialMode(bytes.front()), "Spatial codec fell back on the transform fixture");
        std::span<const std::uint8_t> in(bytes);
        SpatialBlock restored;
        decodeSpatialComponent(in, restored, active, 13);
        require(in.empty(), "Spatial decoder left trailing data");
        require(restored[0] == 0 && std::signbit(restored[0]) && restored[1] == 0 &&
                    !std::signbit(restored[1]) && restored[2] == 13,
                "Spatial codec changed exact zeros or background");
        const auto limit = mode == Codec::ZfpRate ? 0.1f
            : mode == Codec::ZfpAccuracy ? quality.zfpAccuracy : quality.absoluteError;
        for (std::size_t i = 0; i < block.size(); ++i) {
            require(std::abs(block[i] - restored[i]) <= limit, "Spatial codec changed geometry or exceeded error");
        }
        bytes.pop_back();
        requireFailure([&] {
            std::span<const std::uint8_t> corrupt(bytes);
            decodeSpatialComponent(corrupt, restored, active, 13);
        }, "Short spatial payload was accepted");
    }
}

void checkRoundtrip()
{
    const fs::path path = "smallcache-roundtrip.smallvdb";
    const fs::path invalid = "smallcache-invalid.smallvdb";
    struct Cleanup {
        fs::path a, b;
        ~Cleanup() { std::error_code error; fs::remove(a, error); fs::remove(b, error); }
    } cleanup{path, invalid};

    const auto scalar = openvdb::FloatGrid::create(2.0f);
    scalar->setName("density");
    scalar->setGridClass(openvdb::GRID_FOG_VOLUME);
    scalar->insertMeta("test_meta", openvdb::StringMetadata("preserve me"));
    scalar->setTransform(openvdb::math::Transform::createLinearTransform(0.125));
    scalar->transform().postTranslate(openvdb::Vec3d(1, 2, 3));
    auto& tree = scalar->tree();
    tree.addTile(1, {-8, 0, 0}, 4.0f, true);
    tree.addTile(2, {128, 0, 0}, -8.0f, false);
    tree.addTile(3, {4096, 0, 0}, 30.0f, true);
    tree.addTile(1, {-16384, 0, 0}, 2.0f, false);
    tree.addTile(3, {-8192, 0, 0}, 2.0f, false);
    for (int i = 0; i < 270; ++i) tree.setValueOn({i * 8, 4096, 0}, float(i));
    tree.setValueOff({1, 4096, 0}, -4.0f);
    tree.setValueOn({2, 4096, 0}, -3500.0f);

    const auto vector = openvdb::Vec3SGrid::create(openvdb::Vec3f(1, 2, 3));
    vector->setName("vel");
    vector->setGridClass(openvdb::GRID_STAGGERED);
    vector->setVectorType(openvdb::VEC_CONTRAVARIANT_RELATIVE);
    for (int i = 0; i < 8; ++i) {
        vector->tree().setValueOn({i, 0, 0}, openvdb::Vec3f(50.f * i, -0.25f * i, 0));
    }
    vector->tree().setValueOff({0, 1, 0}, {-3, 6, 40});
    const std::array<GridInput, 2> inputs{{{scalar, "density"}, {vector, "vel"}}};
    EncodeSettings settings;
    settings.quality = {Precision::Q8, 0, 0};
    writeVDB(path, inputs, settings);
    const auto grids = readVDB(path);
    require(grids.size() == 2 && info(path)[1].components == 3, "Grid directory lost scalar/vector grids");
    const auto a = openvdb::gridPtrCast<openvdb::FloatGrid>(grids[0]);
    const auto b = openvdb::gridPtrCast<openvdb::Vec3SGrid>(grids[1]);
    require(a && b && scalar->tree().hasSameTopology(a->tree()) &&
                vector->tree().hasSameTopology(b->tree()), "VDB topology changed");
    require(a->getName() == "density" && a->getGridClass() == openvdb::GRID_FOG_VOLUME &&
                a->transform() == scalar->transform() &&
                a->metaValue<std::string>("test_meta") == "preserve me", "VDB metadata changed");
    require(a->background() == 2 && a->tree().getValue({1, 4096, 0}) == -4 &&
                a->tree().getValue({-8, 0, 0}) == 4 && a->tree().getValue({128, 0, 0}) == -8 &&
                a->tree().getValue({4096, 0, 0}) == 30, "Background, inactive values or tiles changed");
    require(b->getGridClass() == openvdb::GRID_STAGGERED &&
                b->getVectorType() == openvdb::VEC_CONTRAVARIANT_RELATIVE &&
                b->background() == vector->background() &&
                b->tree().getValue({0, 1, 0}) == openvdb::Vec3f(-3, 6, 40), "Vector metadata or values changed");
    require(readVDB(path, [](std::string_view name) { return name == "vel"; }).size() == 1,
            "Selective reading did not load exactly one grid");

    fs::copy_file(path, invalid, fs::copy_options::overwrite_existing);
    std::fstream file(invalid, std::ios::in | std::ios::out | std::ios::binary);
    file.seekg(55);
    char byte = 0;
    file.get(byte);
    file.seekp(55);
    file.put(static_cast<char>(byte ^ 1));
    file.close();
    requireFailure([&] { readVDB(invalid); }, "Corrupted chunk was accepted");
    fs::resize_file(invalid, fs::file_size(invalid) - 1);
    requireFailure([&] { readVDB(invalid); }, "Truncated directory was accepted");
    settings.check = [] { throw std::runtime_error("Cancelled"); };
    requireFailure([&] { writeVDB(path, inputs, settings); }, "Cancellation was ignored");
    require(readVDB(path).size() == 2, "Cancelled write replaced the previous cache");
}

} // namespace

int main()
{
    try {
        openvdb::initialize();
        checkCodec();
        checkSpatialCodec();
        checkRoundtrip();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
