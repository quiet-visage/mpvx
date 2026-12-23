#pragma once

// The Google Drive plugin (docs/plugin-system-spec.md §13).

#include "gdrive/options.hpp"
#include "sdk/transport.hpp"

namespace mpvx::gdrive {

// Talks to mpvx until it closes the connection or asks the plugin to stop. Returns what the program
// ends with. Doesn't change anything that belongs to the whole process, because it may be mpvx's.
int run(sdk::Transport& mpvx, const Options& options = {});

} // namespace mpvx::gdrive
