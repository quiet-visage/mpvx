// When plugins run without isolation, and what the user is told (docs/plugin-system-spec.md §7.4,
// E-81…E-86), and what --plugin-dev prints (§16).
#include "plugin/isolation.hpp"
#include "plugin/trace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace mpvx::plugin;

TEST_CASE("Isolation: every cell of the table", "[plugin][isolation]") {
    using enum PluginOrigin;
    const auto cell = [](PluginOrigin origin, std::string_view id, bool allowed, bool works) { return isolation_for(origin, id, allowed, works); };
    // It works here: reviewed plugins are always isolated, others unless the user said otherwise.
    for (const PluginOrigin origin : {Bundled, Index}) {
        for (const bool allowed : {false, true}) REQUIRE(cell(origin, "foo", allowed, true) == Isolation::Isolated);
        REQUIRE(cell(origin, "gdrive", false, true) == Isolation::Isolated);
    }
    for (const PluginOrigin origin : {Unlisted, Development}) {
        REQUIRE(cell(origin, "foo", false, true) == Isolation::Isolated);
        REQUIRE(cell(origin, "foo", true, true) == Isolation::Open);
    }
    // It doesn't.
    for (const PluginOrigin origin : {Bundled, Index, Unlisted, Development}) {
        REQUIRE(cell(origin, "foo", false, false) == Isolation::Blocked);
        REQUIRE(cell(origin, "foo", true, false) == Isolation::Open);
    }
    for (const PluginOrigin origin : {Bundled, Index}) REQUIRE(cell(origin, "gdrive", false, false) == Isolation::Open);  // E-85
    for (const PluginOrigin origin : {Unlisted, Development}) REQUIRE(cell(origin, "gdrive", false, false) == Isolation::Blocked);  // E-86
}

TEST_CASE("Isolation: the reason and the fix", "[plugin][isolation]") {
    const std::filesystem::path launcher = "/opt/mpvx/lib/mpvx/mpvx-plugin-launch";
    const std::string printed = "bwrap: setting up uid map: Permission denied";
    // E-82
    const auto ubuntu = explain_failure(printed, {.restricts_namespaces = true, .has_profile = false}, launcher);
    REQUIRE(ubuntu.reason == "This system needs a one-time permission before mpvx can isolate plugins.");
    REQUIRE(ubuntu.commands ==
            "sudo install -m 644 '/opt/mpvx/share/mpvx/apparmor/mpvx-plugin-launch' /etc/apparmor.d/\n"
            "sudo apparmor_parser -r /etc/apparmor.d/mpvx-plugin-launch");
    // E-83, and systems without the restriction
    for (const AppArmorState state : {AppArmorState{true, true}, AppArmorState{false, false}}) {
        REQUIRE(explain_failure(printed, state, launcher) == IsolationProblem{printed, ""});
    }
    REQUIRE(explain_failure("", {}, launcher).reason == "The sandbox can't be started.");
}

TEST_CASE("Isolation: a program that is missing is named", "[plugin][isolation]") {  // E-84
    const auto no_bwrap = check_isolation(MPVX_PLUGIN_LAUNCH, "/nonexistent/bwrap", {}, nullptr);
    REQUIRE(no_bwrap);
    REQUIRE(no_bwrap->reason == "Bubblewrap isn't installed. Install the package \"bubblewrap\".");
    const auto no_launcher = check_isolation("/nonexistent/mpvx-plugin-launch", "/usr/bin/true", {}, nullptr);
    REQUIRE(no_launcher);
    REQUIRE(no_launcher->reason == "'/nonexistent/mpvx-plugin-launch' is missing. Reinstall mpvx.");
}

TEST_CASE("Isolation: the note for old versions of bubblewrap", "[plugin][isolation]") {  // E-81
    REQUIRE_FALSE(bwrap_note("bubblewrap 0.11.1\n").empty());
    REQUIRE_FALSE(bwrap_note("bubblewrap from somewhere").empty());
    REQUIRE_FALSE(bwrap_note("").empty());
    REQUIRE(bwrap_note("bubblewrap 0.12.0\n").empty());
    REQUIRE(bwrap_note("bubblewrap 1.0.0").empty());
}

TEST_CASE("Trace: secrets are replaced, everything else stays", "[plugin][trace]") {
    REQUIRE(redact(R"({"method":"secrets.set","params":{"key":"token","value":"hunter2"}})" "\n") ==
            R"({"method":"secrets.set","params":{"key":"token","value":"«redacted»"}})");
    const std::string nested = redact(R"({"result":{"url":"https://a","headers":{"Authorization":"Bearer x"},"list":[{"cookies":"c=1"},{"code":"4/0"}]}})");
    for (const char* secret : {"Bearer", "c=1", "4/0"}) REQUIRE_FALSE(nested.contains(secret));
    REQUIRE(nested.contains("https://a"));
    // The number of an error isn't a secret, and neither is the folder "state".
    const std::string harmless = R"({"error":{"code":-32004,"message":"no"},"paths":{"state":"/state"}})";
    REQUIRE(redact(harmless) == harmless);
    REQUIRE(redact("plain text") == "plain text");
    REQUIRE(redact(std::format(R"({{"result":{{"data":"{}","size":9}}}})", std::string(3000, 'A'))) == R"({"result":{"data":"«3000 bytes»","size":9}})");
    REQUIRE(redact(R"({"value":"hunter2")") == "«18 bytes that aren't valid JSON»");
}
