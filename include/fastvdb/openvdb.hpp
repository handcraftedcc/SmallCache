#pragma once

#include <fastvdb/codec.hpp>
#include <fastvdb/read_profile.hpp>
#include <openvdb/openvdb.h>
#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>

namespace fastvdb {

struct GridInput {
    openvdb::GridBase::ConstPtr grid;
    std::string name;
};

using GridFilter = std::function<bool(std::string_view)>;
using WorkCheck = std::function<void()>;

struct EncodeSettings {
    Quality quality;
    bool useLZ4 = true;
    std::function<Quality(std::string_view)> gridQuality;
    WorkCheck check;
    // When set, takes precedence over the legacy useLZ4 flag.
    std::optional<SecondaryCompression> secondaryCompression;
};

struct GridInfo {
    std::string name;
    unsigned components;
    std::uint64_t storedBytes;
};

void writeVDB(const std::filesystem::path& path, std::span<const GridInput> grids,
              const EncodeSettings& settings = {});
openvdb::GridPtrVec readVDB(const std::filesystem::path& path, const GridFilter& filter = {},
                           const WorkCheck& check = {}, ReadProfile* profile = nullptr);
std::vector<GridInfo> info(const std::filesystem::path& path);

} // namespace fastvdb
