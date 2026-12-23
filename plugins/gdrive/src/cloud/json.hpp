#pragma once

// JSON through glaze (docs/google-drive-spec.md §9.2), from the plugin SDK. Included only by
// src/cloud/*.cpp, never by another header, because glaze is slow to compile.

#include "cloud/types.hpp"
#include "sdk/json.hpp"

namespace mpvx::cloud {

namespace json = sdk::json;

} // namespace mpvx::cloud
