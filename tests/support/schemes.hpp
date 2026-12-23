#pragma once

// The address type of a test plugin, for as long as a test runs (docs/plugin-system-spec.md §8.1).

#include "mpvx/remote_uri.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>

namespace mpvx::test {

struct SchemeGuard {
    // <scheme>://{space}/file/{id}, …/folder/{id} and …/top
    SchemeGuard(const std::string& scheme, std::string owner) {
        SchemeTable t = SchemeTable::builtin();
        const std::string space = scheme + "://{space}";
        REQUIRE(t.add({scheme, space + "/file/{id}", space + "/folder/{id}", {space + "/top"}, scheme + ":{id}", std::move(owner)}));
        install_scheme_table(std::move(t));
    }
    ~SchemeGuard() { install_scheme_table(SchemeTable::builtin()); }
    SchemeGuard(const SchemeGuard&) = delete;
    SchemeGuard& operator=(const SchemeGuard&) = delete;
};

} // namespace mpvx::test
