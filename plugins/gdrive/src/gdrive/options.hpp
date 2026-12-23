#pragma once

#include "cloud/types.hpp"

#include <chrono>
#include <cstddef>

namespace mpvx::gdrive {

// Only tests use other values than these.
struct Options {
    cloud::Endpoints endpoints;
    double backoff_scale{1.0};
    std::size_t upload_chunk{std::size_t{8} << 20};
    std::chrono::milliseconds recheck{std::chrono::seconds(60)};  // of accounts that are offline
};

} // namespace mpvx::gdrive
