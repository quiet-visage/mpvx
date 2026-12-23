#pragma once

// Runs a program and waits for it. Blocking: for service threads only.

#include "sdk/error.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::sdk {

struct ProcessResult {
    int exit_code{-1};              // 128 + the signal's number if one ended it
    std::string stdout_data;        // when capture_stdout
    std::vector<std::string> tail;  // last 40 diagnostic lines
};

inline constexpr int kPassedFd = 3;
struct ProcessOptions {
    bool capture_stdout{false};
    std::function<void(std::string_view line)> on_line{};
    const std::atomic<bool>* cancel{nullptr};
    std::size_t max_stdout{64u << 20};
    std::chrono::milliseconds timeout{0};  // 0 = none; then it ends like with `cancel`, but as Timeout
    int pass_fd{-1};                       // a descriptor that the program gets as kPassedFd
};

// posix_spawn, no shell, stdin = /dev/null, own process group, PYTHON* variables removed.
// Cancel: SIGTERM to the group, SIGKILL after 5 s.
[[nodiscard]] Result<ProcessResult> run_process(const std::vector<std::string>& argv, const ProcessOptions& options);
[[nodiscard]] inline Result<ProcessResult> run_process(const std::vector<std::string>& argv, bool capture_stdout,
                                                       std::function<void(std::string_view line)> on_line, const std::atomic<bool>* cancel,
                                                       std::size_t max_stdout = 64u << 20) {
    ProcessOptions o;
    o.capture_stdout = capture_stdout;
    o.on_line = std::move(on_line);
    o.cancel = cancel;
    o.max_stdout = max_stdout;
    return run_process(argv, o);
}

[[nodiscard]] std::string find_executable(std::string_view name);  // "" if not on PATH

} // namespace mpvx::sdk
