#pragma once

// Runs a program and waits for it. Blocking: for service threads only.

#include "sdk/error.hpp"

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::sdk {

struct ProcessResult {
    int exit_code{-1};              // 128 + the signal's number if one ended it
    std::string stdout_data;        // when capture_stdout
    std::vector<std::string> tail;  // last 40 diagnostic lines
};

// posix_spawn, no shell, stdin = /dev/null, own process group, PYTHON* variables removed.
// Cancel: SIGTERM to the group, SIGKILL after 5 s.
[[nodiscard]] Result<ProcessResult> run_process(const std::vector<std::string>& argv, bool capture_stdout,
                                                const std::function<void(std::string_view line)>& on_line,
                                                const std::atomic<bool>* cancel, std::size_t max_stdout = 64u << 20);

[[nodiscard]] std::string find_executable(std::string_view name);  // "" if not on PATH

} // namespace mpvx::sdk
