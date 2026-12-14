// Port contract tests (docs/android-port-spec.md §11.1, T-contract): compiled against the active
// backend, so the same expectations run on desktop (Linux backend) and on the device (Android
// backend, task android:test). Contracts that need the running activity (picker, content://,
// URL intents) are checked in the app instead (android:selftest, Phase 4).
#include "mpvx/platform/debug_flag.hpp"
#include "mpvx/platform/paths.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

TEST_CASE("Paths: app directories are absolute and distinct where they must be", "[contract][paths]") {
    const auto& d = mpvx::platform::Paths{}.dirs();
    for (const fs::path* p : {&d.config, &d.state, &d.data, &d.cache, &d.bulk, &d.user_import}) {
        INFO(p->string());
        REQUIRE(!p->empty());
        REQUIRE(p->is_absolute());
    }
    // Secrets and history live in state, which must never be the cache (the OS clears caches).
    REQUIRE(d.state != d.cache);
    REQUIRE(d.config != d.cache);
}

TEST_CASE("Paths: the cache directory is writable", "[contract][paths]") {
    const auto& d = mpvx::platform::Paths{}.dirs();
    std::error_code ec;
    fs::create_directories(d.cache, ec);
    REQUIRE_FALSE(ec);
    const fs::path probe = d.cache / ".contract-probe";
    {
        std::ofstream out(probe, std::ios::binary | std::ios::trunc);
        out << "probe";
        REQUIRE(out.good());
    }
    REQUIRE(fs::file_size(probe, ec) == 5);
    fs::remove(probe, ec);
}

TEST_CASE("debug_flag: an unset switch reads as unset", "[contract][debug-flag]") {
    REQUIRE_FALSE(mpvx::platform::debug_flag("contract_switch_that_is_never_set").has_value());
}
