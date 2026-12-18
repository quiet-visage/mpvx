#pragma once

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>

namespace mpvx::test {

inline std::string read_fixture(std::string_view name) {
    std::ifstream in(std::filesystem::path(MPVX_TEST_DATA_DIR) / "cloud" / name, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

inline std::string read_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

struct CloudTempDir {
    std::filesystem::path path;
    explicit CloudTempDir(std::string_view name) {
        path = std::filesystem::temp_directory_path() /
               std::format("mpvx_cloud_{}_{}", name, std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::create_directories(path);
    }
    ~CloudTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Polls `pred` until true or the timeout passes.
inline bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

} // namespace mpvx::test
