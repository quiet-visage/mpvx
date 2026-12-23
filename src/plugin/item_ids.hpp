#pragma once

// The IDs plugins see instead of paths (docs/plugin-system-spec.md §5.6). Pure.

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace mpvx::plugin {

// Any thread. id_for() can wait for a disk.
class ItemIds {
public:
    struct Item {
        std::string path;  // or address
        std::string title;
        bool folder{false};
    };

    // `salt`: random, one per installation. Without it, an ID could be compared with the hash of a
    // guessed path.
    explicit ItemIds(std::string salt) : salt_(std::move(salt)) {}

    // The same for every path of the same video, in every session. Remembers the item, so that a
    // plugin can name it later.
    [[nodiscard]] std::string id_for(const Item& item);
    [[nodiscard]] std::optional<Item> find(std::string_view id) const;

private:
    const std::string salt_;
    mutable std::mutex mutex_;  // guards items_
    std::unordered_map<std::string, Item> items_;
};

// 16 random bytes as hex.
[[nodiscard]] std::string random_hex_128();

} // namespace mpvx::plugin
