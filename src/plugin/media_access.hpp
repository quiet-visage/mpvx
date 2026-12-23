#pragma once

// Reading the playing video and adding subtitles to it (docs/plugin-system-spec.md §10.6, §10.7).

#include "mpvx/plugin.hpp"
#include "plugin/wire/player.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::uint64_t kMaxRead = 1u << 20;

// Called on T9. Its work is done on T11, one task after another.
class MediaAccess {
public:
    using Open = std::function<Result<std::shared_ptr<RangeReader>>(const std::string& path)>;
    using Run = std::function<void(std::function<void()>)>;
    // `folder`: makes a folder that plugins can't see, for subtitles. `read`: to T11. `post`: to T9.
    MediaAccess(Open open, std::function<std::expected<std::filesystem::path, std::string>()> folder, Run read, Run post);

    // At most kMaxRead bytes of the open file. The answers come on T9.
    void read(std::uint64_t load, std::string path, std::uint64_t offset, std::uint64_t length, std::function<void(Result<wire::ReadResult>)> answer);
    // Writes a file for the open video. It exists until closed().
    void write_subtitles(std::string_view extension, std::string text, std::function<void(Result<std::filesystem::path>)> answer);
    void closed();  // the video was

private:
    struct File {  // on T11
        std::uint64_t load{0};
        std::shared_ptr<RangeReader> reader;
    };
    Open open_;
    std::function<std::expected<std::filesystem::path, std::string>()> folder_;
    Run read_, post_;
    const std::shared_ptr<File> file_{std::make_shared<File>()};
    bool used_{false};
    std::uint64_t written_{0};
    std::vector<std::filesystem::path> subtitles_;
};

// Whether `text` starts like subtitles of that format: srt, vtt or ass. mpv goes by the content and
// not by the name of a file, and other formats can make it open addresses.
[[nodiscard]] bool looks_like_subtitles(std::string_view format, std::string_view text) noexcept;

[[nodiscard]] std::string base64(std::string_view bytes);

} // namespace mpvx::plugin
