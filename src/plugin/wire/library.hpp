#pragma once

// The library and the queue (docs/plugin-system-spec.md §5.6).

#include <optional>
#include <string>
#include <vector>

namespace mpvx::plugin::wire {

struct Item {
    std::string item, title, kind;  // kind: video or folder
    std::optional<double> duration, position;
    std::optional<bool> watched;
    std::optional<std::string> folder;
};
struct SearchParams {
    std::string query;
    std::optional<int> limit;
};
struct ListParams {
    std::optional<std::string> folder, cursor;
    std::optional<int> limit;
};
struct LimitParams {
    std::optional<int> limit;
};
struct ItemsResult {
    std::vector<Item> items;
    std::optional<std::string> cursor;  // absent = last page
};
struct QueueResult {
    std::vector<Item> items;
    std::optional<int> current;
};
struct QueueAddParams {
    std::string item;
    std::optional<bool> next;
};
struct QueueRemoveParams {
    int index{0};
    std::string item;  // both must match
};

} // namespace mpvx::plugin::wire
