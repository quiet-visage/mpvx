#pragma once

// Providing videos (docs/plugin-system-spec.md §8, §9).

#include "plugin/http_rules.hpp"

#include <glaze/json/raw_string.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mpvx::plugin::wire {

struct HttpSource {
    std::string url;
    std::optional<std::map<std::string, std::string>> headers;
    std::optional<double> expires_in_s;
};
[[nodiscard]] inline plugin::HttpSource http_source(HttpSource h) {
    plugin::HttpSource out{std::move(h.url), {}, h.expires_in_s};
    if (h.headers) out.headers.assign(h.headers->begin(), h.headers->end());
    return out;
}

struct OpenSourceParams {
    std::string uri;
};
struct OpenSourceResult {
    std::string name;
    std::uint64_t size{0};
    std::optional<HttpSource> http;
};
struct RenewParams {
    std::string uri;
    int status{0};
    std::string body;
    int attempt{1};
    std::optional<std::int64_t> retry_after_s;
};
struct RenewResult {  // exactly one
    std::optional<HttpSource> http;
    std::optional<std::int64_t> retry_after_ms;
};
struct ThumbnailParams {
    std::string uri;
    int max_dim{0};
};
struct ThumbnailResult {
    std::optional<HttpSource> http;  // absent = no preview
};

struct Action {
    std::string label, command;
    std::optional<glz::raw_json> args;
};
struct Root {
    std::string uri, space, folder, name;
    std::optional<std::string> detail;
    std::string state;
    std::optional<std::string> message;
    std::optional<bool> add;
    std::optional<Action> action;
};
struct RootsParams {
    std::vector<Root> roots;
    std::optional<std::vector<std::string>> forget;
};
struct RefusedRoot {
    std::string uri, reason;  // reason: limit, already_added, foreign_scheme or invalid
};
struct RootsResult {
    std::vector<std::string> added;
    std::vector<RefusedRoot> refused;
};
struct SyncParams {
    std::string space;
    std::optional<std::string> cursor;  // null = everything
};
struct NodeWire {
    std::string id, name, kind;
    std::optional<std::vector<std::string>> parents;
    std::optional<std::string> target, tag;
    std::optional<std::uint64_t> size;
    std::optional<std::int64_t> mtime_ms;
    std::optional<double> duration;
    std::optional<std::uint32_t> width, height;
    std::optional<bool> thumb;
};
struct PageParams {
    std::string space;
    std::optional<bool> reset;
    std::optional<std::vector<NodeWire>> upsert;
    std::optional<std::vector<std::string>> remove;
    std::optional<std::string> cursor;
    bool done{false};
};

struct SidecarsParams {
    std::string uri;
};
struct Sidecar {
    std::string uri, name, kind;  // kind: subtitle or image
};
struct SidecarsResult {
    std::vector<Sidecar> files;
};
struct ResolveLinkParams {
    std::string url;
};
struct ResolveLinkResult {
    std::string uri, kind;  // kind: file or folder
    std::optional<std::string> name;
};
struct BrowseParams {
    std::optional<std::string> space, folder, cursor;  // no space = the list of spaces
    std::string purpose;                               // library or save
};
struct BrowseEntry {
    std::string space, folder, name;
    bool selectable{true};
    std::optional<std::string> detail;
};
struct BrowseResult {
    std::vector<BrowseEntry> entries;
    std::optional<std::string> cursor;
    bool can_create{false};
};
struct CreateFolderParams {
    std::string space, folder, name;
};

} // namespace mpvx::plugin::wire
