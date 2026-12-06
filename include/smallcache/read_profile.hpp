#pragma once

#include <chrono>

namespace smallcache {

struct ReadProfile {
    using Duration = std::chrono::steady_clock::duration;
    Duration fileRead{};
    Duration checksumWorkers{};
    Duration parallelLeaves{};
    Duration leafDecompressWorkers{};
    Duration leafDecodeWorkers{};
    Duration treeInsertion{};
};

} // namespace smallcache
