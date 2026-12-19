#pragma once

// Helpers shared by all test files.

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <unistd.h>

namespace mpvx::test {

// A fresh directory under the system temp directory, removed with its content on destruction.
struct TempDir {
    std::filesystem::path path;

    explicit TempDir(std::string_view name) {
        // The PID keeps test processes that ctest runs in parallel apart.
        path = std::filesystem::temp_directory_path() /
               std::format("mpvx_test_{}_{}_{}", name, ::getpid(),
                           std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

inline std::string read_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Polls `pred` until it returns true or the timeout passes.
inline bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

} // namespace mpvx::test
