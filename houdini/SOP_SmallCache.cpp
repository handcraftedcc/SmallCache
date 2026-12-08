#include <UT/UT_DSOVersion.h>
#include <smallcache/openvdb.hpp>
#include "geometry.hpp"

#include <GA/GA_Handle.h>
#include <GA/GA_PrimitiveTypes.h>
#include <GU/GU_Detail.h>
#include <GU/GU_DetailHandle.h>
#include <GU/GU_PrimVDB.h>
#include <OP/OP_Input.h>
#include <OP/OP_AutoLockInputs.h>
#include <OP/OP_Operator.h>
#include <OP/OP_OperatorTable.h>
#include <PRM/PRM_TemplateBuilder.h>
#include <SOP/SOP_Node.h>
#include <UT/UT_Interrupt.h>
#include <tools/henv.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <set>

namespace {

using smallcache::Precision;
using smallcache::Quality;
using smallcache::Codec;
using smallcache::SecondaryCompression;
namespace fs = std::filesystem;
enum class Family { VDB, Geo };

std::u8string lowerExtension(const fs::path& path)
{
    auto extension = path.extension().u8string();
    std::ranges::transform(extension, extension.begin(), [](char8_t letter) {
        return letter >= u8'A' && letter <= u8'Z' ? char8_t(letter + (u8'a' - u8'A')) : letter;
    });
    return extension;
}

constexpr auto vdbFileParms = R"DS(
    parm {
        name "file" label "Cache File" type file
        default { "$HIP/cache/$OS.$F4.smallvdb" }
        parmtag { "filechooser_pattern" "*.smallvdb" }
        parmtag { "filechooser_mode" "read_and_write" }
    }
    parm {
        name "gridpattern" label "Grid Pattern" type string default { "*" }
        help "Match VDB grid names using Houdini wildcard patterns."
    }
)DS";

constexpr auto geoFileParms = R"DS(
    parm {
        name "file" label "Cache File" type file
        default { "$HIP/cache/$OS.$F4.smallgeo" }
        parmtag { "filechooser_pattern" "*.smallgeo" }
        parmtag { "filechooser_mode" "read_and_write" }
    }
)DS";

constexpr auto predictiveGeoParm = R"DS(
    parm {
        name "predictive" label "Predictive Encoding" type toggle default { "0" }
        help "Codes polygon connectivity from neighbouring polygons and predicts positions and UVs from adjacent corners. Mesh caches are about 15% smaller when lossless and 35-45% smaller with a position error, but saving and loading take about twice as long. Point clouds gain little."
    }
)DS";

constexpr auto loadParm = R"DS(
    parm {
        name "loadfromdisk" label "Load from Disk" type toggle default { "0" } joinnext
    }
)DS";

constexpr auto reloadParm = R"DS(
    parm { name "reload" label "Reload Cache" type button }
)DS";

constexpr auto saveParms = R"DS(
    group {
        name "caching" label "Caching"
        parm {
            name "save" label "Save to Disk" type button
            disablewhen "{ background_active == 1 }"
        }
        parm {
            name "background_save" label "Save in Background" type button
            joinnext
            disablewhen "{ background_active == 1 }"
            parmtag { "script_callback" "import smallcache_jobs; smallcache_jobs.start(kwargs['node'])" }
            parmtag { "script_callback_language" "python" }
        }
        parm {
            name "background_cancel" label "Cancel" type button
            joinnext
            disablewhen "{ background_active == 0 }"
            parmtag { "script_callback" "import smallcache_jobs; smallcache_jobs.cancel(kwargs['node'])" }
            parmtag { "script_callback_language" "python" }
        }
        parm {
            name "background_resume" label "Resume" type button
            disablewhen "{ background_active == 1 } { background_resumable == 0 }"
            parmtag { "script_callback" "import smallcache_jobs; smallcache_jobs.resume(kwargs['node'])" }
            parmtag { "script_callback_language" "python" }
        }
        parm {
            name "background_status" label "Background Save" type string default { "" }
            disablewhen "{ background_active == 0 } { background_active == 1 }"
            hidewhen "{ background_status == '' }"
            parmtag { "sidefx::save_value" "0" }
        }
        parm {
            name "background_active" label "Background Active" type toggle default { "0" } invisible
            parmtag { "sidefx::save_value" "0" }
        }
        parm {
            name "background_resumable" label "Background Resumable" type toggle default { "0" } invisible
            parmtag { "sidefx::save_value" "0" }
        }
        parm {
            name "background_frameonly" label "Background Worker" type toggle default { "0" } invisible
            parmtag { "sidefx::save_value" "0" }
        }
        parm {
            name "frame_mode" label "Evaluate As" type ordinal default { "0" }
            menu { "single" "Single Frame" "range" "Frame Range" }
        }
        parm {
            name "frames" label "Start / End / Increment" type intvector size 3
            default { [ "$FSTART" hscript-expr ] [ "$FEND" hscript-expr ] "1" }
            disablewhen "{ frame_mode == 0 }"
        }
        parm {
            name "status" label "Last Save" type string default { "" }
            disablewhen "{ save == 0 } { save == 1 }"
        }
    }
)DS";

constexpr auto vdbCompressionParms = R"DS(
    group {
        name "compression" label "Compression Settings"
        parm {
            name "preset" label "Compression Preset" type ordinal default { "2" }
            menu {
                "lossless" "Lossless (Exact Values)"
                "high" "High Quality (0.03% Error)"
                "balanced" "Balanced (0.3% Error)"
                "compact" "Compact (1.5% Error)"
                "preview" "Preview (3% Error)"
                "draft" "Draft (6% Error, Smallest)"
                "custom" "Custom"
            }
            disablewhen "{ codec == zfp_rate } { codec == zfp_accuracy }"
            help "Ordered from exact values to the smallest files. Choosing a preset fills in Precision, Absolute Error, Relative Error, and Secondary Compression. Editing any of those settings switches the preset to Custom. The percentage is the Relative Error. ZFP codecs use their own rate or accuracy instead."
        }
        parm {
            name "codec" label "Codec" type ordinal default { "0" }
            menu { "quantization" "Quantization" "zfp_rate" "ZFP (Fixed Rate)"
                   "zfp_accuracy" "ZFP (Fixed Accuracy)" "wavelet" "Haar Wavelet" }
        }
        parm {
            name "zfp_rate" label "ZFP Rate (Bits/Voxel)" type float default { "4" }
            range { 1! 32! }
            hidewhen "{ codec != zfp_rate }"
        }
        parm {
            name "zfp_accuracy" label "ZFP Absolute Error" type float default { "0.001" }
            hidewhen "{ codec != zfp_accuracy }"
        }
        parm {
            name "precision" label "Precision" type ordinal default { "0" }
            menu { "adaptive" "Adaptive" "q4" "4 bit" "q8" "8 bit" "q16" "16 bit" "raw" "Lossless" }
            hidewhen "{ codec == zfp_rate } { codec == zfp_accuracy }"
            help "Adaptive picks the bit depth per block from the error tolerances. Haar Wavelet supports Adaptive and Lossless."
        }
        parm {
            name "absolute" label "Absolute Error" type float default { "0.000001" }
            hidewhen "{ codec == zfp_rate } { codec == zfp_accuracy } { precision == raw } { codec == quantization precision != adaptive }"
        }
        parm {
            name "relative" label "Relative Error" type float default { "0.003" }
            hidewhen "{ codec == zfp_rate } { codec == zfp_accuracy } { precision == raw } { codec == quantization precision != adaptive }"
        }
        parm {
            name "secondary" label "Secondary Compression" type ordinal default { "2" }
            menu { "none" "None" "lz4" "LZ4" "zstd" "Zstandard" }
            help "Zstandard gives the smallest files at about the same speed as LZ4. None stores the chunks directly."
        }
        multiparm {
            name "overrides" label "Per-Grid Overrides" default 0
            parm {
                name "field#" label "Grid Pattern" type string default { "" } joinnext
            }
            parm {
                name "fieldprecision#" label "Precision" type ordinal default { "2" }
                menu { "adaptive" "Adaptive" "q4" "4 bit" "q8" "8 bit" "q16" "16 bit" "raw" "Lossless" }
            }
        }
    }
)DS";

constexpr auto geoCompressionParms = R"DS(
    group {
        name "compression" label "Compression Settings"
        parm {
            name "preset" label "Compression Preset" type ordinal default { "0" }
            menu {
                "lossless" "Lossless (Exact Values)"
                "high" "High Quality (0.1 mm)"
                "balanced" "Balanced (1 mm)"
                "compact" "Compact (5 mm)"
                "preview" "Preview (2 cm)"
                "draft" "Draft (10 cm, Smallest)"
                "custom" "Custom"
            }
            help "Ordered from exact values to the smallest files. The distance is the Max Position Error, assuming 1 Houdini unit is 1 metre. Choosing a preset fills in Max Position Error, Max Attribute Component Error, and Secondary Compression. Editing any of those settings switches the preset to Custom."
        }
        parm {
            name "positionerror" label "Max Position Error (Houdini Units)" type float default { "0" }
            range { 0! 0.01 }
            help "Maximum Euclidean distance between each original and reconstructed float32 point position. Zero keeps positions exact."
        }
        parm {
            name "attributeerror" label "Max Attribute Component Error" type float default { "0" }
            range { 0! 0.01 }
            help "Default absolute error for attributes matched by Quantize Attributes. Zero keeps them exact."
        }
        parm {
            name "secondary" label "Secondary Compression" type ordinal default { "1" }
            menu { "lz4" "LZ4" "zstd" "Zstandard" "none" "None" "rans" "Entropy (rANS)" }
            help "Zstandard is used by every preset. LZ4 saves a little faster, but lossy files can be twice as large. Entropy (rANS) keeps the smaller of rANS and Zstandard per chunk and is slower."
        }
        parm {
            name "zstdlevel" label "Zstandard Level" type integer default { "5" }
            range { 1! 9! }
            hidewhen "{ secondary == lz4 } { secondary == none }"
            help "Zstandard effort, also used by Entropy (rANS). 1 is fastest, 9 gives the smallest files but saves much more slowly. Loading speed is about the same at every level."
        }
        parm {
            name "attributepattern" label "Quantize Attributes" type string default { "Cd N uv rest v" }
            help "Houdini wildcard patterns for Float32 and Float16 attributes that use Max Attribute Component Error. The default covers colour, normals, UVs, rest positions, and velocity. Clear it to keep all attributes other than P exact. Use Attribute Overrides to give a match its own error limit or keep it exact."
        }
        parm {
            name "excludeattributes" label "Exclude Attributes" type string default { "" }
            help "Optional Houdini wildcard patterns for attributes of any owner to leave out of the cache, such as solver profiling data (for example paradigm_profile). Point P is always kept."
        }
        multiparm {
            name "attributeoverrides" label "Attribute Overrides" default 0
            parm {
                name "attributeowner#" label "Owner" type ordinal default { "0" }
                menu { "any" "Any" "point" "Point" "vertex" "Vertex" "primitive" "Primitive" "detail" "Detail" }
                joinnext
            }
            parm {
                name "attributematch#" label "Attribute Pattern" type string default { "" }
                help "The first matching rule wins. Use the position controls for point P. IDs always stay exact."
            }
            parm {
                name "attributeencoding#" label "Accuracy" type ordinal default { "0" }
                menu { "exact" "Lossless" "absolute" "Absolute Error" "relative" "Relative Error" }
                joinnext
            }
            parm {
                name "attributeabsolute#" label "Max Component Error" type float default { "0.001" }
                range { 0! 0.01 }
                hidewhen "{ attributeencoding# != absolute }"
                help "Maximum absolute error in the attribute's units."
            }
            parm {
                name "attributerelative#" label "Max Component Error (%)" type float default { "1" }
                range { 0! 100! }
                hidewhen "{ attributeencoding# != relative }"
                help "Error is limited to this percentage of each original component's magnitude. Zero-valued components stay exact."
            }
        }
    }
)DS";

Precision precision(exint index)
{
    constexpr std::array modes{Precision::Adaptive, Precision::Q4, Precision::Q8,
                               Precision::Q16, Precision::Raw};
    if (index < 0 || index >= static_cast<exint>(modes.size())) {
        throw std::runtime_error("Invalid SmallCache VDB precision");
    }
    return modes[static_cast<std::size_t>(index)];
}

struct Override {
    UT_StringHolder pattern;
    Precision mode;
};

bool matches(const std::string& name, const UT_StringHolder& pattern)
{
    return !pattern.isstring() || UT_StringHolder(name.c_str()).multiMatch(pattern.c_str());
}

class SmallCacheSop final : public SOP_Node {
public:
    SmallCacheSop(OP_Network* network, const char* name, OP_Operator* op, Family family)
        : SOP_Node(network, name, op), family(family) {}

    template<Family family>
    static OP_Node* create(OP_Network* network, const char* name, OP_Operator* op)
    {
        return new SmallCacheSop(network, name, op, family);
    }

    static int saveButton(void* data, int, fpreal64 time, const PRM_Template*)
    {
        auto& self = *static_cast<SmallCacheSop*>(data);
        std::size_t written = 0;
        std::string status;
        try {
            self.save(time, written);
            status = "Saved " + std::to_string(written) + (written == 1 ? " frame" : " frames");
        } catch (const std::exception& error) {
            status = "Saved " + std::to_string(written) + " frames. " + error.what();
            self.addError(SOP_MESSAGE, error.what());
        }
        self.setString(status.c_str(), CH_STRING_LITERAL, "status", 0, time);
        return 1;
    }

    static int reloadButton(void* data, int, fpreal64, const PRM_Template*)
    {
        static_cast<SmallCacheSop*>(data)->forceRecook();
        return 1;
    }

protected:
    OP_ERROR cookMySop(OP_Context& context) override
    {
        const auto time = context.getTime();
        if (!evalInt("loadfromdisk", 0, time) || evalInt("background_frameonly", 0, time)) {
            if (getInput(0)) {
                OP_AutoLockInputs inputs(this);
                if (inputs.lock(context) >= UT_ERROR_ABORT) return error();
                return duplicateSource(0, context);
            }
            gdp->clearAndDestroy();
            return error();
        }
        gdp->clearAndDestroy();
        try {
            UT_AutoInterrupt interrupt("Loading SmallCache");
            const auto check = [&] {
                if (interrupt.wasInterrupted()) throw std::runtime_error("SmallCache load interrupted");
            };
            if (family == Family::Geo) {
                smallcache::loadGeo(cachePath(time), *gdp, check);
            } else {
                loadVdb(cachePath(time), time, check);
            }
        } catch (const std::exception& failure) {
            gdp->clearAndDestroy();
            addError(SOP_MESSAGE, failure.what());
        }
        return error();
    }

private:
    void loadVdb(const fs::path& path, fpreal time, const smallcache::Check& check)
    {
        const auto pattern = text("gridpattern", time);
        const auto grids = smallcache::readVDB(path,
            [&](std::string_view name) { return matches(std::string(name), pattern); }, check);
        if (grids.empty()) throw std::runtime_error("No VDB grids matched the grid pattern");
        for (const auto& grid : grids) {
            auto* prim = GU_PrimVDB::buildFromGrid(*gdp, grid, nullptr, grid->getName().c_str());
            prim->syncAttrsFromMetadata();
        }
    }

    UT_StringHolder text(const char* parm, fpreal time)
    {
        UT_StringHolder value;
        evalString(value, parm, 0, time);
        return value;
    }

    fs::path cachePath(fpreal time)
    {
        const auto value = text("file", time);
        auto path = fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(value.c_str())));
        const auto expected = family == Family::VDB ? u8".smallvdb" : u8".smallgeo";
        if (lowerExtension(path) != expected) {
            throw std::runtime_error(std::string("Cache File must end in ") + cacheExtension());
        }
        return path;
    }

    const char* cacheExtension() const { return family == Family::VDB ? ".smallvdb" : ".smallgeo"; }

    static constexpr exint customPreset = static_cast<exint>(smallcache::GeoPreset::Custom);

    static exint secondaryIndex(SecondaryCompression compression)
    {
        switch (compression) {
        case SecondaryCompression::LZ4: return 0;
        case SecondaryCompression::Zstandard: return 1;
        case SecondaryCompression::None: return 2;
        case SecondaryCompression::Rans: return 3;
        }
        throw std::runtime_error("Invalid SmallCache Geo secondary compression");
    }

    smallcache::GeoPreset geoPreset(fpreal time)
    {
        const auto preset = evalInt("preset", 0, time);
        if (preset < 0 || preset > customPreset) throw std::runtime_error("Invalid SmallCache Geo compression preset");
        return static_cast<smallcache::GeoPreset>(preset);
    }

    SecondaryCompression geoSecondary(fpreal time)
    {
        switch (evalInt("secondary", 0, time)) {
        case 0: return SecondaryCompression::LZ4;
        case 1: return SecondaryCompression::Zstandard;
        case 2: return SecondaryCompression::None;
        case 3: return SecondaryCompression::Rans;
        default: throw std::runtime_error("Invalid SmallCache Geo secondary compression");
        }
    }

    void writeGeoSettings(const smallcache::GeoSettings& settings, fpreal time)
    {
        setFloat("positionerror", 0, time, settings.positionError);
        setFloat("attributeerror", 0, time, settings.attributeError);
        setInt("secondary", 0, time, secondaryIndex(settings.compression));
    }

public:
    static int geoPresetChanged(void* data, int, fpreal64 time, const PRM_Template*)
    {
        auto& self = *static_cast<SmallCacheSop*>(data);
        try {
            const auto preset = self.geoPreset(time);
            if (preset != smallcache::GeoPreset::Custom) self.writeGeoSettings(smallcache::geoSettings(preset), time);
        } catch (const std::exception& error) {
            self.addError(SOP_MESSAGE, error.what());
        }
        return 1;
    }

    static int geoValueChanged(void* data, int, fpreal64 time, const PRM_Template*)
    {
        auto& self = *static_cast<SmallCacheSop*>(data);
        try {
            const auto preset = self.geoPreset(time);
            if (preset == smallcache::GeoPreset::Custom) return 1;
            const auto expected = smallcache::geoSettings(preset);
            const auto same = [](double a, double b) { return std::abs(a - b) <= 1e-12 * std::max(1.0, std::abs(b)); };
            if (!same(self.evalFloat("positionerror", 0, time), expected.positionError) ||
                !same(self.evalFloat("attributeerror", 0, time), expected.attributeError) ||
                self.evalInt("secondary", 0, time) != secondaryIndex(expected.compression)) {
                self.setInt("preset", 0, time, customPreset);
            }
        } catch (const std::exception& error) {
            self.addError(SOP_MESSAGE, error.what());
        }
        return 1;
    }

private:
    smallcache::GeoSettings geoCompression(fpreal time)
    {
        smallcache::GeoSettings settings;
        settings.positionError = evalFloat("positionerror", 0, time);
        settings.attributeError = evalFloat("attributeerror", 0, time);
        settings.compression = geoSecondary(time);
        settings.predictive = evalInt("predictive", 0, time) != 0;
        settings.zstdLevel = static_cast<int>(std::clamp<exint>(evalInt("zstdlevel", 0, time), 1, 9));
        return settings;
    }

    smallcache::GeoAttributes geoAttributes(fpreal time)
    {
        using smallcache::AttributeOwner;
        smallcache::GeoAttributes attributes{text("attributepattern", time), {}, text("excludeattributes", time)};
        const auto count = evalInt("attributeoverrides", 0, time);
        for (exint index = 1; index <= count; ++index) {
            const auto suffix = std::to_string(index);
            auto pattern = text(("attributematch" + suffix).c_str(), time);
            if (!pattern.isstring()) continue;
            const auto owner = evalInt(("attributeowner" + suffix).c_str(), 0, time);
            if (owner < 0 || owner > static_cast<exint>(AttributeOwner::Detail)) {
                throw std::runtime_error("Invalid SmallCache Geo attribute owner");
            }
            smallcache::FloatError limit;
            switch (evalInt(("attributeencoding" + suffix).c_str(), 0, time)) {
            case 0: break;
            case 1: limit.absolute = evalFloat(("attributeabsolute" + suffix).c_str(), 0, time); break;
            case 2: limit.relative = evalFloat(("attributerelative" + suffix).c_str(), 0, time) / 100; break;
            default: throw std::runtime_error("Invalid SmallCache Geo attribute accuracy");
            }
            std::optional<AttributeOwner> scope;
            if (owner != 0) scope = static_cast<AttributeOwner>(owner);
            attributes.overrides.push_back({scope, std::move(pattern), limit});
        }
        return attributes;
    }

    smallcache::EncodeSettings vdbCompression(fpreal time)
    {
        smallcache::EncodeSettings settings;
        const auto codec = evalInt("codec", 0, time);
        switch (codec) {
        case 0: case 3:
            settings.quality = vdbQuality(time, codec == 0);
            settings.quality.codec = codec == 0 ? Codec::Quantization : Codec::Wavelet;
            break;
        case 1:
            settings.quality.codec = Codec::ZfpRate;
            settings.quality.zfpRate = float(evalFloat("zfp_rate", 0, time));
            break;
        case 2:
            settings.quality.codec = Codec::ZfpAccuracy;
            settings.quality.zfpAccuracy = float(evalFloat("zfp_accuracy", 0, time));
            break;
        default: throw std::runtime_error("Invalid SmallCache VDB codec");
        }
        switch (evalInt("secondary", 0, time)) {
        case 0: settings.secondaryCompression = SecondaryCompression::None; break;
        case 1: settings.secondaryCompression = SecondaryCompression::LZ4; break;
        case 2: settings.secondaryCompression = SecondaryCompression::Zstandard; break;
        default: throw std::runtime_error("Invalid SmallCache VDB secondary compression");
        }
        std::vector<Override> overrides;
        const auto count = evalInt("overrides", 0, time);
        for (exint index = 1; index <= count; ++index) {
            const auto suffix = std::to_string(index);
            auto pattern = text(("field" + suffix).c_str(), time);
            if (pattern.isstring()) {
                overrides.push_back({std::move(pattern),
                                     precision(evalInt(("fieldprecision" + suffix).c_str(), 0, time))});
            }
        }
        if (!overrides.empty()) {
            settings.gridQuality = [quality = settings.quality, overrides = std::move(overrides)](
                                       std::string_view field) {
                auto result = quality;
                for (const auto& entry : overrides) {
                    if (matches(std::string(field), entry.pattern)) {
                        result.precision = entry.mode;
                        if (entry.mode != Precision::Adaptive) result.codec = Codec::Quantization;
                        break;
                    }
                }
                return result;
            };
        }
        return settings;
    }

    // Menu indices of the VDB preset and secondary compression parms.
    static constexpr exint vdbCustomPreset = 6;
    static constexpr exint vdbZstandard = 2;

    static exint precisionIndex(Precision value)
    {
        switch (value) {
        case Precision::Adaptive: return 0;
        case Precision::Q4: return 1;
        case Precision::Q8: return 2;
        case Precision::Q16: return 3;
        case Precision::Raw: return 4;
        }
        throw std::runtime_error("Invalid SmallCache VDB precision");
    }

    // Values of the Lossless, High Quality, Balanced, Compact, Preview, and Draft presets. Every
    // preset also selects Zstandard, which is smaller than LZ4 at a similar speed.
    static Quality vdbPresetQuality(exint preset)
    {
        switch (preset) {
        case 0: return {Precision::Raw, 0, 0};
        case 1: return {Precision::Adaptive, 0.0000001f, 0.0003f};
        case 2: return {};
        case 3: return {Precision::Adaptive, 0.00001f, 0.015f};
        case 4: return {Precision::Adaptive, 0.00001f, 0.03f};
        case 5: return {Precision::Adaptive, 0.00001f, 0.06f};
        default: throw std::runtime_error("Invalid SmallCache VDB compression preset");
        }
    }

    // Haar Wavelet supports Adaptive and Lossless precision; fixed bit depths use Adaptive.
    Quality vdbQuality(fpreal time, bool quantized)
    {
        auto mode = precision(evalInt("precision", 0, time));
        if (!quantized && mode != Precision::Raw) mode = Precision::Adaptive;
        return {mode, float(evalFloat("absolute", 0, time)), float(evalFloat("relative", 0, time))};
    }

    void writeVdbQuality(const Quality& quality, fpreal time)
    {
        setInt("precision", 0, time, precisionIndex(quality.precision));
        setFloat("absolute", 0, time, quality.absoluteError);
        setFloat("relative", 0, time, quality.relativeError);
        setInt("secondary", 0, time, vdbZstandard);
    }

public:
    static int vdbPresetChanged(void* data, int, fpreal64 time, const PRM_Template*)
    {
        auto& self = *static_cast<SmallCacheSop*>(data);
        try {
            const auto preset = self.evalInt("preset", 0, time);
            if (preset != vdbCustomPreset) self.writeVdbQuality(vdbPresetQuality(preset), time);
        } catch (const std::exception& error) {
            self.addError(SOP_MESSAGE, error.what());
        }
        return 1;
    }

    static int vdbValueChanged(void* data, int, fpreal64 time, const PRM_Template*)
    {
        auto& self = *static_cast<SmallCacheSop*>(data);
        try {
            const auto preset = self.evalInt("preset", 0, time);
            if (preset == vdbCustomPreset) return 1;
            const auto expected = vdbPresetQuality(preset);
            const auto same = [](double a, double b) { return std::abs(a - b) <= 1e-6 * std::max(1e-12, std::abs(b)); };
            const bool raw = expected.precision == Precision::Raw;
            if (self.evalInt("secondary", 0, time) != vdbZstandard ||
                self.evalInt("precision", 0, time) != precisionIndex(expected.precision) ||
                (!raw && (!same(self.evalFloat("absolute", 0, time), expected.absoluteError) ||
                          !same(self.evalFloat("relative", 0, time), expected.relativeError)))) {
                self.setInt("preset", 0, time, vdbCustomPreset);
            }
        } catch (const std::exception& error) {
            self.addError(SOP_MESSAGE, error.what());
        }
        return 1;
    }

private:
    void save(fpreal time, std::size_t& written)
    {
        if (evalInt("background_active", 0, time)) {
            throw std::runtime_error("A background SmallCache save is active on this node");
        }
        auto* source = CAST_SOPNODE(getInputFollowingOutputs(0));
        if (!source) throw std::runtime_error("Connect a source before saving");
        const auto output = source == getInput(0) ? getInputReferenceConst(0)->getInputItemOutputIndex() : 0;
        OP_Context context(time);
        std::vector<std::pair<fpreal, fs::path>> frames;
        const bool backgroundFrame = evalInt("background_frameonly", 0, time) != 0;
        if (backgroundFrame || evalInt("frame_mode", 0, time) == 0) {
            frames.emplace_back(time, cachePath(time));
        } else {
            const auto start = evalInt("frames", 0, time);
            const auto end = evalInt("frames", 1, time);
            const auto step = evalInt("frames", 2, time);
            if (start > end || step <= 0 || start < -1000000000 || end > 1000000000) {
                throw std::runtime_error("Frame Range requires Start ≤ End and a positive Increment");
            }
            std::set<fs::path::string_type> unique;
            for (auto frame = start;; frame += step) {
                context.setFrame(fpreal(frame));
                auto path = cachePath(context.getTime());
                auto key = fs::absolute(path).lexically_normal().native();
#ifdef _WIN32
                std::ranges::transform(key, key.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
#endif
                if (!unique.insert(std::move(key)).second) {
                    throw std::runtime_error(std::string(
                        "Frame Range requires a unique Cache File per frame, such as $OS.$F4") + cacheExtension());
                }
                frames.emplace_back(context.getTime(), std::move(path));
                if (step > end - frame) break;
            }
        }

        UT_AutoInterrupt progress("Saving SmallCache");
        bool cachedCurrentFrame = false;
        for (const auto& [frameTime, path] : frames) {
            const auto check = [&] {
                if (progress.wasInterrupted(int(written * 100 / frames.size()))) {
                    throw std::runtime_error("SmallCache save interrupted");
                }
            };
            check();
            context.setTime(frameTime);
            const auto handle = output == 0 ? source->getCookedGeoHandle(context)
                                            : source->cookOutput(context, output, this);
            const GU_DetailHandleAutoReadLock lock(handle);
            const auto* detail = lock.getGdp();
            if (!detail || source->error() >= UT_ERROR_ABORT) throw std::runtime_error("Could not cook cache input");
            if (family == Family::Geo) {
                smallcache::saveGeo(path, *detail, geoCompression(frameTime),
                                    geoAttributes(frameTime), check);
            } else {
                saveVdb(path, *detail, frameTime, check);
            }
            ++written;
            cachedCurrentFrame |= std::abs(frameTime - time) < 1e-9;
        }
        if (cachedCurrentFrame && !backgroundFrame) {
            setInt("loadfromdisk", 0, time, 1);
            forceRecook();
        }
    }

    void saveVdb(const fs::path& path, const GU_Detail& detail, fpreal time, const smallcache::Check& check)
    {
        const auto pattern = text("gridpattern", time);
        std::vector<smallcache::GridInput> grids;
        const GA_ROHandleS names(detail.findPrimitiveAttribute("name"));
        for (GA_Iterator it(detail.getPrimitiveRange()); !it.atEnd(); ++it) {
            const auto* primitive = detail.getPrimitive(*it);
            if (primitive->getTypeId() != GA_PRIMVDB) continue;
            const auto& vdb = *static_cast<const GU_PrimVDB*>(primitive);
            const char* fallback = vdb.getGridName();
            const std::string name = names.isValid() ? names.get(*it).toStdString() : (fallback ? fallback : "");
            if (!matches(name, pattern)) continue;
            const auto& sourceGrid = vdb.getGrid();
            auto grid = sourceGrid.copyGridWithNewTree();
            // The source detail stays locked while the writer reads the shared tree.
            grid->setTree(std::const_pointer_cast<openvdb::TreeBase>(sourceGrid.constBaseTreePtr()));
            GU_PrimVDB::createMetadataFromGridAttrs(*grid, vdb, detail);
            grids.push_back({std::move(grid), name});
        }
        auto settings = vdbCompression(time);
        settings.check = check;
        smallcache::writeVDB(path, grids, settings);
    }

    Family family;
};

// SmallCache.json sets SMALLCACHE to the repository, which holds the node icons. Falls back to a
// built-in Houdini icon when the package variable or the file is missing.
std::string nodeIcon(const char* file, const char* fallback)
{
    if (const char* root = HoudiniGetenv("SMALLCACHE"); root && *root) {
        const auto path = fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(root))) / "icons" / file;
        std::error_code error;
        if (fs::is_regular_file(path, error)) {
            const auto text = path.generic_u8string();
            return std::string(text.begin(), text.end());
        }
    }
    return fallback;
}

template<Family family>
void registerNode(OP_OperatorTable* table, const char* type, const char* name)
{
    static const std::string ds = std::string("{ name parameters\n") + loadParm + reloadParm +
        (family == Family::Geo ? predictiveGeoParm : "") +
        (family == Family::VDB ? vdbFileParms : geoFileParms) + saveParms +
        (family == Family::VDB ? vdbCompressionParms : geoCompressionParms) + "}";
    static PRM_TemplateBuilder builder(UT_StringHolder(type), ds.c_str());
    if (builder.justBuilt()) {
        builder.setCallback("reload", SmallCacheSop::reloadButton);
        builder.setCallback("save", SmallCacheSop::saveButton);
        builder.setNoCook("status", true);
        builder.setNoCook("background_status", true);
        builder.setNoCook("background_active", true);
        builder.setNoCook("background_resumable", true);
        builder.setNoCook("background_frameonly", true);
        if constexpr (family == Family::VDB) {
            builder.setCallback("preset", SmallCacheSop::vdbPresetChanged);
            builder.setCallback("precision", SmallCacheSop::vdbValueChanged);
            builder.setCallback("absolute", SmallCacheSop::vdbValueChanged);
            builder.setCallback("relative", SmallCacheSop::vdbValueChanged);
            builder.setCallback("secondary", SmallCacheSop::vdbValueChanged);
        } else {
            builder.setCallback("preset", SmallCacheSop::geoPresetChanged);
            builder.setCallback("positionerror", SmallCacheSop::geoValueChanged);
            builder.setCallback("attributeerror", SmallCacheSop::geoValueChanged);
            builder.setCallback("secondary", SmallCacheSop::geoValueChanged);
        }
    }
    auto* op = new OP_Operator(type, name, SmallCacheSop::create<family>, builder.templates(), 0u, 1u);
    op->setOpTabSubMenuPath(family == Family::VDB ? "SmallCache/VDB" : "SmallCache/Geo");
    op->setIconName(family == Family::VDB ? nodeIcon("TinyVDB.svg", "SOP_vdb").c_str()
                                          : nodeIcon("TinyGeo.svg", "SOP_filecache").c_str());
    table->addOperator(op);
}

} // namespace

void newSopOperator(OP_OperatorTable* table)
{
    openvdb::initialize();
    registerNode<Family::VDB>(table, "smallcache_vdb", "SmallCache VDB");
    registerNode<Family::Geo>(table, "smallcache_geo", "SmallCache Geo");
}
