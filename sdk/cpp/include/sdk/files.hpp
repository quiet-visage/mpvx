#pragma once

// Small files that a program keeps for itself.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::sdk {

// Replaces `file` completely or not at all, also if the power fails. Only its owner can read it.
// Creates missing folders.
[[nodiscard]] bool write_private_file(const std::filesystem::path& file, std::string_view data);

// nullopt if it can't be read, or is longer than `max`.
[[nodiscard]] std::optional<std::string> read_file(const std::filesystem::path& file, std::size_t max = std::size_t{64} << 20);

// Keeps other mpvx windows and their plugins, which share the folder, from changing the files in it
// meanwhile. Locks the folder itself, so that nothing is left behind. Gives up after 2 seconds,
// because a network drive may never give the lock. Not twice in one thread.
class FolderLock {
public:
    explicit FolderLock(const std::filesystem::path& folder);
    ~FolderLock();
    FolderLock(const FolderLock&) = delete;
    FolderLock& operator=(const FolderLock&) = delete;

private:
    int fd_;
};

} // namespace mpvx::sdk
