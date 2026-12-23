#pragma once

// What a plugin shows in mpvx (docs/plugin-system-spec.md §10.4, §10.5).

#include <glaze/json/raw_string.hpp>

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::plugin::wire {

struct ToastParams {
    std::string text;
};
struct NotifyParams {
    std::string title, body;
};

struct ConfirmParams {
    std::string title, text;
    std::string confirm;  // the label of the button
    std::optional<bool> danger;
};
struct ConfirmResult {
    bool confirmed{false};
};
struct FormParams {
    std::string title;
    std::optional<std::string> text;
    glz::raw_json fields{"[]"};
    std::string submit;  // the label of the button
};
struct FormResult {
    glz::raw_json values{"{}"};
};
struct PickFileParams {
    std::string title;
    std::optional<std::vector<std::string>> extensions;  // without the dot
};
struct PickFileResult {
    std::string name, data;  // data: base64
};
struct PickFolderParams {
    std::string title;
    std::string purpose;  // library or save
    std::optional<std::string> space;
};
struct PickFolderResult {
    std::string space, folder, name;
};

struct PageAction {
    std::string label, command;
    std::optional<glz::raw_json> args;
    std::optional<bool> danger;
};
struct PageRow {
    std::optional<std::string> icon;
    std::string title;
    std::optional<std::string> detail, state;
    std::optional<double> progress;
    std::optional<std::vector<PageAction>> actions;
};
struct PageSection {
    std::string title;
    std::optional<std::string> kind;  // list (default) or steps
    std::vector<PageRow> rows;
};
struct PageUiParams {
    std::vector<PageSection> sections;
};

struct JobPhase {
    std::string label;
    double done{0}, total{0};  // total 0 = unknown
};
struct JobParams {
    std::string id, title;
    std::optional<std::string> detail;
    std::string state;  // queued, running, paused, failed or done
    std::optional<std::vector<JobPhase>> phases;
    std::optional<std::string> unit;
    std::optional<double> eta_s;
    std::optional<std::string> message;
    std::optional<std::vector<PageAction>> actions;
};
struct JobRemoveParams {
    std::string id;
};

} // namespace mpvx::plugin::wire
