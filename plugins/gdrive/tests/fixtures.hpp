#pragma once

#include "support/test_util.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace mpvx::test {

inline std::string read_fixture(std::string_view name) {
    std::ifstream in(std::filesystem::path(MPVX_GDRIVE_TEST_DATA) / name, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace mpvx::test
