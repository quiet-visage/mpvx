#pragma once

// Starting, stopping, settings and commands (docs/plugin-system-spec.md §5.4–§5.6). In every wire
// struct the member names are the JSON names, and std::optional means "may be absent".

#include <glaze/json/raw_string.hpp>

#include <optional>
#include <string>
#include <vector>

namespace mpvx::plugin::wire {

struct Empty {};

struct HostInfo {
    std::string name, version, platform;
};
struct Paths {
    std::string state, cache, run;
};
struct InitializeParams {
    int protocol{0};
    HostInfo host;
    std::string instance;
    Paths paths;
    std::vector<std::string> permissions;
    glz::raw_json settings{"{}"};
    std::optional<std::vector<std::string>> folders{};  // the user's library folders from this plugin
};
struct InitializeResult {
    int protocol{0};
    std::optional<std::vector<std::string>> subscribe;
};
struct SettingsChangedParams {
    glz::raw_json values{"{}"};  // every setting, not only the changed one
};
struct CommandContext {
    std::string source;  // player, item, link, global, settings, page, job or error
    std::optional<std::string> item{}, uri{}, folder{}, job{};
};
struct CommandRunParams {
    std::string command;
    glz::raw_json args{"{}"};
    CommandContext context;
};
struct CommandRunResult {
    std::optional<std::string> open_url;
};
struct SetAutostartParams {
    bool enabled{false};
};

} // namespace mpvx::plugin::wire
