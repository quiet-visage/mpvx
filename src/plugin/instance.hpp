#pragma once

// The folders in which plugins make their sockets: one per plugin and mpvx window
// (docs/plugin-system-spec.md §7.1).

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace mpvx::plugin {

class Instance {
public:
    // `runtime_dir`: ".../mpvx", private to the user.
    explicit Instance(std::filesystem::path runtime_dir);
    ~Instance();  // deletes this window's folders
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    [[nodiscard]] const std::string& id() const noexcept { return id_; }
    // Makes <runtime_dir>/<plugin>/<id> and returns <runtime_dir>/<plugin>. Deletes the folders there
    // that belong to windows which are gone. A name that starts with a dot is for mpvx itself: no
    // plugin sees that folder.
    [[nodiscard]] std::expected<std::filesystem::path, std::string> prepare(std::string_view plugin);

private:
    std::filesystem::path root_;
    std::string id_;
    int lock_{-1};
};

// Creates a folder that only the user can open, and its parents. "" or why it failed.
[[nodiscard]] std::string make_private_folder(const std::filesystem::path& folder);

} // namespace mpvx::plugin
