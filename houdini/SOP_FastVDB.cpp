#include <UT/UT_DSOVersion.h>
#include <fastvdb/openvdb.hpp>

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

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <set>

namespace {

using fastvdb::Precision;
using fastvdb::Quality;
using fastvdb::Codec;
using fastvdb::SecondaryCompression;
namespace fs = std::filesystem;
enum class Mode { Cache, Read, Write };

constexpr auto fileParms = R"DS(
    parm {
        name "file" label "Cache File" type file
        default { "$HIP/cache/$OS.$F4.fvdb" }
        parmtag { "filechooser_pattern" "*.fvdb" }
        parmtag { "filechooser_mode" "read_and_write" }
    }
    parm {
        name "gridpattern" label "Grid Pattern" type string default { "*" }
        help "Match VDB grid names using Houdini wildcard patterns."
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
            parmtag { "script_callback" "import fastvdb_jobs; fastvdb_jobs.start(kwargs['node'])" }
            parmtag { "script_callback_language" "python" }
        }
        parm {
            name "background_cancel" label "Cancel" type button
            joinnext
            disablewhen "{ background_active == 0 }"
            parmtag { "script_callback" "import fastvdb_jobs; fastvdb_jobs.cancel(kwargs['node'])" }
            parmtag { "script_callback_language" "python" }
        }
        parm {
            name "background_resume" label "Resume" type button
            disablewhen "{ background_active == 1 } { background_resumable == 0 }"
            parmtag { "script_callback" "import fastvdb_jobs; fastvdb_jobs.resume(kwargs['node'])" }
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
    group {
        name "compression" label "Compression Settings"
        parm {
            name "codec" label "Codec" type ordinal default { "0" }
            menu { "quantization" "Quantization" "zfp_rate" "ZFP (Fixed Rate)"
                   "zfp_accuracy" "ZFP (Fixed Accuracy)" "wavelet" "Haar Wavelet" }
        }
        parm {
            name "zfp_rate" label "ZFP Rate (Bits/Voxel)" type float default { "4" }
            range { 1! 32! }
            hidewhen "{ codec != 1 }"
        }
        parm {
            name "zfp_accuracy" label "ZFP Absolute Error" type float default { "0.001" }
            hidewhen "{ codec != 2 }"
        }
        parm {
            name "preset" label "Compression Preset" type ordinal default { "1" }
            menu {
                "high" "High Fidelity"
                "balanced" "Balanced"
                "compact" "Compact"
                "lossless" "Lossless"
                "custom" "Custom"
            }
            hidewhen "{ codec == 1 } { codec == 2 }"
        }
        parm {
            name "precision" label "Precision" type ordinal default { "0" }
            menu { "adaptive" "Adaptive" "q4" "4 bit" "q8" "8 bit" "q16" "16 bit" "raw" "Lossless" }
            hidewhen "{ preset != 4 } { codec != 0 }"
        }
        parm {
            name "absolute" label "Absolute Error" type float default { "0.000001" }
            hidewhen "{ preset != 4 } { codec == 1 } { codec == 2 } { codec == 0 precision != 0 }"
        }
        parm {
            name "relative" label "Relative Error" type float default { "0.003" }
            hidewhen "{ preset != 4 } { codec == 1 } { codec == 2 } { codec == 0 precision != 0 }"
        }
        parm {
            name "secondary" label "Secondary Compression" type ordinal default { "1" }
            menu { "none" "None" "lz4" "LZ4" "zstd" "Zstandard" }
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

Precision precision(exint index)
{
    constexpr std::array modes{Precision::Adaptive, Precision::Q4, Precision::Q8,
                               Precision::Q16, Precision::Raw};
    if (index < 0 || index >= static_cast<exint>(modes.size())) {
        throw std::runtime_error("Invalid FastVDB precision");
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

class FastVDBSop final : public SOP_Node {
public:
    FastVDBSop(OP_Network* network, const char* name, OP_Operator* op, Mode mode)
        : SOP_Node(network, name, op), mode(mode) {}

    template<Mode mode>
    static OP_Node* create(OP_Network* network, const char* name, OP_Operator* op)
    {
        return new FastVDBSop(network, name, op, mode);
    }

    static int saveButton(void* data, int, fpreal64 time, const PRM_Template*)
    {
        auto& self = *static_cast<FastVDBSop*>(data);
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
        static_cast<FastVDBSop*>(data)->forceRecook();
        return 1;
    }

protected:
    OP_ERROR cookMySop(OP_Context& context) override
    {
        const auto time = context.getTime();
        if (mode == Mode::Write || (mode == Mode::Cache &&
            (!evalInt("loadfromdisk", 0, time) || evalInt("background_frameonly", 0, time)))) {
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
            const auto pattern = text("gridpattern", time);
            UT_AutoInterrupt interrupt("Loading FastVDB");
            const auto grids = fastvdb::readVDB(cachePath(time),
                [&](std::string_view name) { return matches(std::string(name), pattern); },
                [&] {
                    if (interrupt.wasInterrupted()) throw std::runtime_error("FastVDB load interrupted");
                });
            if (grids.empty()) throw std::runtime_error("No VDB grids matched the grid pattern");
            for (const auto& grid : grids) {
                auto* prim = GU_PrimVDB::buildFromGrid(*gdp, grid, nullptr, grid->getName().c_str());
                prim->syncAttrsFromMetadata();
            }
        } catch (const std::exception& failure) {
            gdp->clearAndDestroy();
            addError(SOP_MESSAGE, failure.what());
        }
        return error();
    }

private:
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
        auto extension = path.extension().u8string();
        std::ranges::transform(extension, extension.begin(), [](char8_t letter) {
            return letter >= u8'A' && letter <= u8'Z' ? char8_t(letter + (u8'a' - u8'A')) : letter;
        });
        if (extension != u8".fvdb") throw std::runtime_error("Cache File must end in .fvdb");
        return path;
    }

    fastvdb::EncodeSettings compression(fpreal time)
    {
        fastvdb::EncodeSettings settings;
        const auto codec = evalInt("codec", 0, time);
        switch (codec) {
        case 0: case 3:
            settings.quality = presetQuality(time, codec == 0);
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
        default: throw std::runtime_error("Invalid FastVDB codec");
        }
        switch (evalInt("secondary", 0, time)) {
        case 0: settings.secondaryCompression = SecondaryCompression::None; break;
        case 1: settings.secondaryCompression = SecondaryCompression::LZ4; break;
        case 2: settings.secondaryCompression = SecondaryCompression::Zstandard; break;
        default: throw std::runtime_error("Invalid FastVDB secondary compression");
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

    Quality presetQuality(fpreal time, bool quantized)
    {
        switch (evalInt("preset", 0, time)) {
        case 0: return {Precision::Adaptive, 0.0000001f, 0.0003f};
        case 1: return {};
        case 2: return {Precision::Adaptive, 0.00001f, 0.015f};
        case 3: return {Precision::Raw, 0, 0};
        case 4:
            return {quantized ? precision(evalInt("precision", 0, time)) : Precision::Adaptive,
                    float(evalFloat("absolute", 0, time)), float(evalFloat("relative", 0, time))};
        default: throw std::runtime_error("Invalid FastVDB compression preset");
        }
    }

    void save(fpreal time, std::size_t& written)
    {
        if (evalInt("background_active", 0, time)) {
            throw std::runtime_error("A background FastVDB save is active on this node");
        }
        auto* source = CAST_SOPNODE(getInputFollowingOutputs(0));
        if (!source) throw std::runtime_error("Connect a VDB source before saving");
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
                    throw std::runtime_error("Frame Range requires a unique Cache File per frame, such as $OS.$F4.fvdb");
                }
                frames.emplace_back(context.getTime(), std::move(path));
                if (step > end - frame) break;
            }
        }

        UT_AutoInterrupt progress("Saving FastVDB");
        bool cachedCurrentFrame = false;
        for (const auto& [frameTime, path] : frames) {
            const auto check = [&] {
                if (progress.wasInterrupted(int(written * 100 / frames.size()))) {
                    throw std::runtime_error("FastVDB save interrupted");
                }
            };
            check();
            context.setTime(frameTime);
            const auto handle = output == 0 ? source->getCookedGeoHandle(context)
                                            : source->cookOutput(context, output, this);
            const GU_DetailHandleAutoReadLock lock(handle);
            const auto* detail = lock.getGdp();
            if (!detail || source->error() >= UT_ERROR_ABORT) throw std::runtime_error("Could not cook VDB input");
            const auto pattern = text("gridpattern", frameTime);
            std::vector<fastvdb::GridInput> grids;
            const GA_ROHandleS names(detail->findPrimitiveAttribute("name"));
            for (GA_Iterator it(detail->getPrimitiveRange()); !it.atEnd(); ++it) {
                const auto* primitive = detail->getPrimitive(*it);
                if (primitive->getTypeId() != GA_PRIMVDB) continue;
                const auto& vdb = *static_cast<const GU_PrimVDB*>(primitive);
                const char* fallback = vdb.getGridName();
                const std::string gridName = names.isValid() ? names.get(*it).toStdString()
                                                            : (fallback ? fallback : "");
                if (!matches(gridName, pattern)) continue;
                const auto& sourceGrid = vdb.getGrid();
                auto grid = sourceGrid.copyGridWithNewTree();
                // The source detail stays locked while the writer reads the shared tree.
                grid->setTree(std::const_pointer_cast<openvdb::TreeBase>(sourceGrid.constBaseTreePtr()));
                GU_PrimVDB::createMetadataFromGridAttrs(*grid, vdb, *detail);
                grids.push_back({std::move(grid), gridName});
            }
            auto settings = compression(frameTime);
            settings.check = check;
            fastvdb::writeVDB(path, grids, settings);
            ++written;
            cachedCurrentFrame |= std::abs(frameTime - time) < 1e-9;
        }
        if (mode == Mode::Cache && cachedCurrentFrame && !backgroundFrame) {
            setInt("loadfromdisk", 0, time, 1);
            forceRecook();
        }
    }

    Mode mode;
};

template<Mode mode>
void registerNode(OP_OperatorTable* table, const char* type, const char* name, unsigned minInputs,
                  unsigned maxInputs)
{
    static const std::string ds = std::string("{ name parameters\n") +
        (mode == Mode::Cache ? loadParm : "") + (mode != Mode::Write ? reloadParm : "") +
        fileParms + (mode != Mode::Read ? saveParms : "") + "}";
    static PRM_TemplateBuilder builder(UT_StringHolder(type), ds.c_str());
    if (builder.justBuilt()) {
        if constexpr (mode != Mode::Write) builder.setCallback("reload", FastVDBSop::reloadButton);
        if constexpr (mode != Mode::Read) {
            builder.setCallback("save", FastVDBSop::saveButton);
            builder.setNoCook("status", true);
            builder.setNoCook("background_status", true);
            builder.setNoCook("background_active", true);
            builder.setNoCook("background_resumable", true);
            builder.setNoCook("background_frameonly", true);
        }
    }
    auto* op = new OP_Operator(type, name, FastVDBSop::create<mode>, builder.templates(),
                               minInputs, maxInputs, nullptr,
                               mode == Mode::Read ? OP_FLAG_GENERATOR : 0);
    op->setOpTabSubMenuPath("Volume/FastVDB");
    op->setIconName("SOP_vdb");
    table->addOperator(op);
}

} // namespace

void newSopOperator(OP_OperatorTable* table)
{
    openvdb::initialize();
    registerNode<Mode::Cache>(table, "fastvdb_filecache", "FastVDB File Cache", 0, 1);
    registerNode<Mode::Read>(table, "fastvdb_read", "FastVDB Read", 0, 0);
    registerNode<Mode::Write>(table, "fastvdb_write", "FastVDB Write", 1, 1);
}
