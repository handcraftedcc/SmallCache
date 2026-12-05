#include <fastvdb/openvdb.hpp>
#include <openvdb/io/File.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>

#ifdef SMALLCACHE_CLI
#include "geometry.hpp"
#endif
#ifdef SMALLCACHE_HDK
#include <UT/UT_Main.h>
#endif

namespace {

using namespace fastvdb;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

openvdb::GridPtrVec loadNative(const fs::path& path)
{
    openvdb::io::File file(path.string());
    file.open(false);
    return *file.getGrids();
}

void saveNative(const fs::path& path, const openvdb::GridPtrVec& grids)
{
    openvdb::io::File(path.string()).write(grids);
}

std::vector<GridInput> inputs(const openvdb::GridPtrVec& grids)
{
    std::vector<GridInput> result;
    for (const auto& grid : grids) result.push_back({grid, grid->getName()});
    return result;
}

float number(const std::string& text)
{
    std::size_t end = 0;
    const auto value = std::stof(text, &end);
    if (end != text.size()) throw std::invalid_argument("Invalid error tolerance: " + text);
    return value;
}

EncodeSettings parseSettings(int argc, char** argv, int start)
{
    EncodeSettings settings;
    bool fixedBits = false, rate = false, accuracy = false, adaptiveError = false;
    for (int i = start; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--no-lz4") {
            settings.secondaryCompression = SecondaryCompression::None;
            continue;
        }
        if (++i >= argc) throw std::invalid_argument("Missing value for " + std::string(option));
        const std::string value(argv[i]);
        if (option == "--codec") {
            if (value == "quantization") settings.quality.codec = Codec::Quantization;
            else if (value == "zfp") settings.quality.codec = Codec::ZfpRate;
            else if (value == "wavelet") settings.quality.codec = Codec::Wavelet;
            else throw std::invalid_argument("Expected --codec quantization, zfp or wavelet");
        } else if (option == "--secondary") {
            if (value == "none") settings.secondaryCompression = SecondaryCompression::None;
            else if (value == "lz4") settings.secondaryCompression = SecondaryCompression::LZ4;
            else if (value == "zstd") settings.secondaryCompression = SecondaryCompression::Zstandard;
            else throw std::invalid_argument("Unknown secondary compression: " + value);
        } else if (option == "--bits") {
            fixedBits = true;
            if (value == "4") settings.quality.precision = Precision::Q4;
            else if (value == "8") settings.quality.precision = Precision::Q8;
            else if (value == "16") settings.quality.precision = Precision::Q16;
            else if (value == "32") settings.quality.precision = Precision::Raw;
            else if (value == "adaptive") settings.quality.precision = Precision::Adaptive;
            else throw std::invalid_argument("Expected --bits adaptive, 4, 8, 16 or 32");
        } else if (option == "--abs") {
            settings.quality.absoluteError = number(value);
            adaptiveError = true;
        } else if (option == "--rel") {
            settings.quality.relativeError = number(value);
            adaptiveError = true;
        } else if (option == "--rate") {
            settings.quality.zfpRate = number(value);
            rate = true;
        } else if (option == "--accuracy") {
            settings.quality.zfpAccuracy = number(value);
            accuracy = true;
        } else throw std::invalid_argument("Unknown option: " + std::string(option));
    }
    if (settings.quality.codec == Codec::ZfpRate) {
        if (fixedBits || adaptiveError || (rate && accuracy)) {
            throw std::invalid_argument("With ZFP, choose either --rate or --accuracy");
        }
        if (accuracy) settings.quality.codec = Codec::ZfpAccuracy;
    } else if (rate || accuracy || (fixedBits && settings.quality.codec == Codec::Wavelet)) {
        throw std::invalid_argument("Fixed rate and accuracy require ZFP. Bit depth requires quantization.");
    }
    validateQuality(settings.quality);
    return settings;
}

struct Error {
    std::uint64_t count = 0;
    std::uint64_t leaves = 0;
    double absoluteSum = 0;
    double squares = 0;
    double maximum = 0;
};

template<class Grid>
void compare(const Grid& original, const Grid& restored, Error& error)
{
    if (!original.tree().hasSameTopology(restored.tree()) ||
        original.transform() != restored.transform()) {
        throw std::runtime_error("Benchmark round-trip changed topology or transform: " + original.getName());
    }
    auto accessor = restored.getConstAccessor();
    for (auto leaf = original.tree().cbeginLeaf(); leaf; ++leaf) {
        const auto* other = accessor.probeConstLeaf(leaf->origin());
        if (!other) throw std::runtime_error("Benchmark round-trip lost a leaf");
        ++error.leaves;
        const auto* a = leaf->buffer().data();
        const auto* b = other->buffer().data();
        const auto add = [&](float x, float y) {
            if ((std::isnan(x) && std::isnan(y)) || x == y) {
                ++error.count;
                return;
            }
            const auto difference = std::abs(double(x) - y);
            ++error.count;
            error.absoluteSum += difference;
            error.squares += difference * difference;
            error.maximum = std::max(error.maximum, difference);
        };
        for (auto voxel = leaf->getValueMask().beginOn(); voxel; ++voxel) {
            const auto index = voxel.pos();
            if constexpr (std::is_same_v<typename Grid::ValueType, float>) {
                add(a[index], b[index]);
            } else {
                for (unsigned c = 0; c < 3; ++c) add(a[index][c], b[index][c]);
            }
        }
    }
}

struct Scratch {
    fs::path directory;
    explicit Scratch(const fs::path& output)
    {
        std::mt19937_64 random(std::random_device{}());
        do {
            directory = output.parent_path() / (".fvdb-benchmark-" + std::to_string(random()));
        } while (!fs::create_directory(directory));
    }
    ~Scratch()
    {
        std::error_code ignored;
        fs::remove(directory / "baseline.vdb", ignored);
        fs::remove(directory / "test.fvdb", ignored);
        fs::remove(directory, ignored);
    }
};

void benchmark(const fs::path& input, const fs::path& output, const EncodeSettings& settings)
{
    if (fs::exists(output) && fs::equivalent(input, output)) {
        throw std::invalid_argument("Benchmark CSV would overwrite the source");
    }
    if (!output.parent_path().empty()) fs::create_directories(output.parent_path());
    Scratch scratch(output);
    const auto inputSize = fs::file_size(input);
    const auto original = loadNative(input);
    std::ofstream csv(output);
    csv.exceptions(std::ios::failbit | std::ios::badbit);
    csv << "mode,input_bytes,cache_bytes,save_ms,load_ms,grid_count,leaf_count,active_components,"
           "mae,rmse,max_error\n" << std::setprecision(9);

    for (const std::string_view mode : {"vdb_float32", "vdb_half", "fvdb"}) {
        const bool fast = mode == "fvdb";
        const auto path = scratch.directory / (fast ? "test.fvdb" : "baseline.vdb");
        auto native = original;
        if (!fast) {
            for (auto& grid : native) {
                grid = grid->copyGrid();
                grid->setSaveFloatAsHalf(mode == "vdb_half");
            }
        }
        const auto beginSave = Clock::now();
        if (fast) writeVDB(path, inputs(original), settings);
        else saveNative(path, native);
        const auto endSave = Clock::now();
        const auto restored = fast ? readVDB(path) : loadNative(path);
        const auto endLoad = Clock::now();
        Error error;
        if (original.size() != restored.size()) throw std::runtime_error("Benchmark lost a grid");
        for (std::size_t i = 0; i < original.size(); ++i) {
            const auto& a = original[i];
            const auto& b = restored[i];
            if (a->getName() != b->getName() || a->type() != b->type()) {
                throw std::runtime_error("Benchmark grid name or type changed");
            }
            if (a->isType<openvdb::FloatGrid>()) {
                compare(*openvdb::gridConstPtrCast<openvdb::FloatGrid>(a),
                        *openvdb::gridConstPtrCast<openvdb::FloatGrid>(b), error);
            } else if (a->isType<openvdb::Vec3SGrid>()) {
                compare(*openvdb::gridConstPtrCast<openvdb::Vec3SGrid>(a),
                        *openvdb::gridConstPtrCast<openvdb::Vec3SGrid>(b), error);
            } else {
                throw std::runtime_error("Unsupported benchmark grid type: " + a->type());
            }
        }
        const auto samples = std::max<std::uint64_t>(error.count, 1);
        const auto millis = [](auto elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
        csv << mode << ',' << inputSize << ',' << fs::file_size(path) << ','
            << millis(endSave - beginSave) << ',' << millis(endLoad - endSave) << ','
            << original.size() << ',' << error.leaves << ',' << error.count << ','
            << error.absoluteSum / samples << ',' << std::sqrt(error.squares / samples) << ','
            << error.maximum << '\n';
    }
}

void profileReads(const fs::path& input, int repeats)
{
    if (repeats < 1 || repeats > 1000) throw std::invalid_argument("Expected 1–1000 profile reads");
    const auto millis = [](auto elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
    std::cout << "run,total_ms,read_ms,checksum_worker_ms,parallel_leaf_ms,"
                 "decompress_worker_ms,decode_worker_ms,insert_ms\n" << std::setprecision(7);
    for (int i = 1; i <= repeats; ++i) {
        ReadProfile profile;
        const auto start = Clock::now();
        auto grids = readVDB(input, {}, {}, &profile);
        const auto elapsed = Clock::now() - start;
        std::cout << i << ',' << millis(elapsed) << ',' << millis(profile.fileRead) << ','
                  << millis(profile.checksumWorkers) << ',' << millis(profile.parallelLeaves) << ','
                  << millis(profile.leafDecompressWorkers) << ',' << millis(profile.leafDecodeWorkers)
                  << ',' << millis(profile.treeInsertion) << '\n';
    }
}

} // namespace

#ifdef SMALLCACHE_HDK
static int run(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
    try {
#ifdef SMALLCACHE_CLI
        const std::string_view family = argc > 1 ? argv[1] : "";
        if (family == "geo") return geoCommand(argc - 1, argv + 1);
        if (family == "vdb") {
            --argc;
            ++argv;
        } else {
            std::cerr << "smallcache vdb --help\nsmallcache geo --help\n";
            return family == "--help" ? 0 : 2;
        }
        constexpr auto tool = "smallcache vdb";
#else
        constexpr auto tool = "fvdb";
#endif
        openvdb::initialize();
        const std::string_view command = argc > 1 ? argv[1] : "";
        if (command == "info" && argc == 3) {
            for (const auto& grid : info(argv[2])) {
                std::cout << std::quoted(grid.name) << ' '
                          << (grid.components == 1 ? "Float32" : "Vec3f") << ' '
                          << grid.storedBytes << " bytes\n";
            }
        } else if (command == "encode" && argc >= 4) {
            writeVDB(argv[3], inputs(loadNative(argv[2])), parseSettings(argc, argv, 4));
        } else if (command == "decode" && (argc == 4 || (argc == 6 && std::string_view(argv[4]) == "--grid"))) {
            const auto grids = readVDB(argv[2], [&](std::string_view name) { return argc == 4 || name == argv[5]; });
            if (grids.empty()) throw std::runtime_error("No VDB grids matched");
            saveNative(argv[3], grids);
        } else if (command == "benchmark" && argc >= 4) {
            benchmark(argv[2], argv[3], parseSettings(argc, argv, 4));
        } else if (command == "profile" && (argc == 3 || argc == 4)) {
            profileReads(argv[2], argc == 4 ? std::stoi(argv[3]) : 5);
        } else {
            std::cerr << tool << " encode input.vdb output.fvdb [encode options]\n"
                      << tool << " decode input.fvdb output.vdb [--grid name]\n"
                      << tool << " info input.fvdb\n"
                      << tool << " benchmark input.vdb results.csv [encode options]\n"
                      << tool << " profile input.fvdb [repeats]\n"
                         "Encode options:\n"
                         "  --codec quantization [--bits adaptive|4|8|16|32] [--abs error] [--rel error]\n"
                         "  --codec zfp [--rate bits | --accuracy error]\n"
                         "  --codec wavelet [--abs error] [--rel error]\n"
                         "  --secondary none|lz4|zstd (default: lz4)\n"
                         "  --no-lz4 (alias for --secondary none)\n";
            return command == "--help" ? 0 : 2;
        }
    } catch (const std::exception& error) {
        std::cerr << "SmallCache: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

#ifdef SMALLCACHE_HDK
UT_MAIN(run)
#endif
