#include "geometry.hpp"

#include <smallcache/geometry.hpp>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>

#ifdef SMALLCACHE_HDK
#include "../houdini/geometry.hpp"
#include <GA/GA_SaveOptions.h>
#include <GU/GU_Detail.h>
#include <chrono>
#include <fstream>
#endif

namespace {

namespace fs = std::filesystem;
using namespace smallcache;

fs::path pathFromUtf8(const char* name)
{
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(name)));
}

#ifdef SMALLCACHE_HDK

GeoPreset parsePreset(std::string_view name)
{
    if (name == "lossless") return GeoPreset::Lossless;
    if (name == "high") return GeoPreset::High;
    if (name == "balanced") return GeoPreset::Balanced;
    if (name == "compact") return GeoPreset::Compact;
    if (name == "preview") return GeoPreset::Preview;
    if (name == "draft") return GeoPreset::Draft;
    throw std::invalid_argument("Invalid geometry preset: " + std::string(name));
}

struct Options {
    GeoSettings settings;
    GeoAttributes attributes;
};

double parseTolerance(const std::string& value)
{
    std::size_t end = 0;
    const auto number = std::stod(value, &end);
    if (end != value.size()) throw std::invalid_argument("Invalid error tolerance: " + value);
    return number;
}

GeoAttributeOverride parseAttributeOverride(const std::string& selector, FloatError error)
{
    std::optional<AttributeOwner> owner;
    auto pattern = selector.c_str();
    if (const auto separator = selector.find(':'); separator != std::string::npos) {
        const std::string_view scope(selector.data(), separator);
        if (scope == "point") owner = AttributeOwner::Point;
        else if (scope == "vertex") owner = AttributeOwner::Vertex;
        else if (scope == "primitive") owner = AttributeOwner::Primitive;
        else if (scope == "detail") owner = AttributeOwner::Detail;
        else if (scope != "any") throw std::invalid_argument("Invalid attribute owner: " + std::string(scope));
        pattern += separator + 1;
    }
    if (!*pattern) throw std::invalid_argument("An attribute override requires a pattern");
    return {owner, UT_StringHolder(pattern), error};
}

Options parseOptions(int argc, char** argv)
{
    auto preset = GeoPreset::Lossless;
    bool predictive = false;
    std::optional<double> positionError, attributeError;
    std::optional<smallcache::SecondaryCompression> secondary;
    std::optional<int> zstdLevel;
    GeoAttributes attributes;
    for (int i = 4; i < argc;) {
        const std::string_view option = argv[i++];
        if (option == "--predictive") {
            predictive = true;
            continue;
        }
        if (i >= argc) throw std::invalid_argument("Missing value for " + std::string(option));
        const std::string value = argv[i++];
        if (option == "--preset") {
            preset = parsePreset(value);
        } else if (option == "--secondary") {
            using smallcache::SecondaryCompression;
            if (value == "lz4") secondary = SecondaryCompression::LZ4;
            else if (value == "zstd") secondary = SecondaryCompression::Zstandard;
            else if (value == "none") secondary = SecondaryCompression::None;
            else if (value == "rans") secondary = SecondaryCompression::Rans;
            else throw std::invalid_argument("Invalid secondary compression: " + value);
        } else if (option == "--attributes") {
            attributes.pattern = UT_StringHolder(value.c_str());
        } else if (option == "--position-error" || option == "--attribute-error") {
            (option == "--position-error" ? positionError : attributeError) = parseTolerance(value);
        } else if (option == "--zstd-level") {
            zstdLevel = std::stoi(value);
            if (*zstdLevel < 1 || *zstdLevel > 9) throw std::invalid_argument("--zstd-level must be between 1 and 9");
        } else if (option == "--exclude-attributes") {
            attributes.exclude = UT_StringHolder(value.c_str());
        } else if (option == "--keep-attribute") {
            attributes.overrides.push_back(parseAttributeOverride(value, {}));
        } else if (option == "--attribute-absolute" || option == "--attribute-relative") {
            if (i >= argc) throw std::invalid_argument("Missing error tolerance for " + std::string(option));
            const auto tolerance = parseTolerance(argv[i++]);
            const auto error = option == "--attribute-absolute" ? FloatError{tolerance, 0}
                                                               : FloatError{0, tolerance / 100};
            attributes.overrides.push_back(parseAttributeOverride(value, error));
        } else {
            throw std::invalid_argument("Unknown geometry option: " + std::string(option));
        }
    }
    auto settings = geoSettings(preset);
    settings.predictive = predictive;
    if (positionError) settings.positionError = *positionError;
    if (attributeError) settings.attributeError = *attributeError;
    if (secondary) settings.compression = *secondary;
    if (zstdLevel) settings.zstdLevel = *zstdLevel;
    return {settings, std::move(attributes)};
}

void loadNative(GU_Detail& detail, const char* path)
{
    if (!detail.load(path)) throw std::runtime_error("Houdini could not read " + std::string(path));
}

std::string utf8(const fs::path& path)
{
    const auto bytes = path.u8string();
    return std::string(bytes.begin(), bytes.end());
}

void benchmark(const char* input, const fs::path& report, const Options& options)
{
    using Clock = std::chrono::steady_clock;
    const auto ms = [](auto elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
    GU_Detail source;
    loadNative(source, input);

    const auto stamp = Clock::now().time_since_epoch().count();
    const auto workspace = report.parent_path() / (".smallcache-benchmark-" + std::to_string(stamp));
    if (!fs::create_directory(workspace)) throw std::runtime_error("Could not create benchmark workspace");
    const auto native = workspace / "frame.bgeo.sc";
    const auto encoded = workspace / "frame.smallgeo";
    const auto cleanup = [&] {
        std::error_code ignored;
        fs::remove(native, ignored);
        fs::remove(encoded, ignored);
        fs::remove(workspace, ignored);
    };
    try {
        const auto nativeFile = utf8(native);
        const auto nativeStart = Clock::now();
        if (!source.save(nativeFile.c_str(), nullptr)) throw std::runtime_error("Could not save benchmark BGEO");
        const auto nativeSaved = Clock::now();
        GU_Detail restoredNative;
        loadNative(restoredNative, nativeFile.c_str());
        const auto nativeLoaded = Clock::now();

        const auto geoStart = Clock::now();
        saveGeo(encoded, source, options.settings, options.attributes);
        const auto geoSaved = Clock::now();
        GU_Detail restoredGeo;
        loadGeo(encoded, restoredGeo);
        const auto geoLoaded = Clock::now();
        std::ofstream output(report);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << "format,bytes,save_ms,load_ms,points,vertices,primitives\n";
        const auto counts = [&](const GU_Detail& detail) {
            output << ',' << detail.getNumPoints() << ',' << detail.getNumVertices()
                   << ',' << detail.getNumPrimitives() << '\n';
        };
        output << "bgeo.sc," << fs::file_size(native) << ',' << ms(nativeSaved - nativeStart)
               << ',' << ms(nativeLoaded - nativeSaved);
        counts(restoredNative);
        output << "smallgeo," << fs::file_size(encoded) << ',' << ms(geoSaved - geoStart)
               << ',' << ms(geoLoaded - geoSaved);
        counts(restoredGeo);
        output.close();
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
}

#endif

} // namespace

int geoCommand(int argc, char** argv)
{
    const std::string_view command = argc > 1 ? argv[1] : "";
    if (command == "info" && argc == 3) {
        for (const auto& stream : geometryInfo(pathFromUtf8(argv[2]))) {
            constexpr std::string_view owners[]{"", "Point", "Vertex", "Primitive", "Detail"};
            if (stream.owner) {
                std::cout << owners[static_cast<std::size_t>(*stream.owner)] << ' ' << std::quoted(stream.name);
            } else {
                std::cout << (stream.name.empty() ? "Native BGEO" : stream.name);
            }
            std::cout << ' ' << stream.storedBytes << " bytes\n";
        }
        return 0;
    }
#ifdef SMALLCACHE_HDK
    if (command == "encode" && argc >= 4) {
        const auto options = parseOptions(argc, argv);
        GU_Detail source;
        loadNative(source, argv[2]);
        saveGeo(pathFromUtf8(argv[3]), source, options.settings, options.attributes);
        return 0;
    }
    if (command == "decode" && argc == 4) {
        GU_Detail restored;
        loadGeo(pathFromUtf8(argv[2]), restored);
        if (!restored.save(argv[3], nullptr)) throw std::runtime_error("Houdini could not save decoded geometry");
        return 0;
    }
    if (command == "benchmark" && argc >= 4) {
        benchmark(argv[2], pathFromUtf8(argv[3]), parseOptions(argc, argv));
        return 0;
    }
    std::cerr << "smallcache geo encode input.bgeo.sc output.smallgeo [options]\n"
                 "smallcache geo decode input.smallgeo output.bgeo.sc\n"
                 "smallcache geo benchmark input.bgeo.sc results.csv [options]\n"
                 "Options: --preset lossless|high|balanced|compact|preview|draft (default lossless)\n"
                 "         --predictive\n"
                 "         --secondary zstd|lz4|none|rans (default zstd)\n"
                 "         --zstd-level 1-9 (default 5; 1 fastest, 9 smallest)\n"
                 "         --position-error distance --attribute-error value\n"
                 "         --attributes 'pattern' (attributes using --attribute-error, default 'Cd N uv rest v')\n"
                 "         --exclude-attributes 'pattern' (leave out, e.g. paradigm_profile)\n"
                 "         --keep-attribute [owner:]pattern\n"
                 "         --attribute-absolute [owner:]pattern value\n"
                 "         --attribute-relative [owner:]pattern percent\n"
                 "Owners: any, point, vertex, primitive, detail. First matching override wins.\n";
#else
    std::cerr << "Geo encode, decode and benchmark require the Houdini adapter.\n";
#endif
    std::cerr << "smallcache geo info input.smallgeo\n";
    return command == "--help" ? 0 : 2;
}
