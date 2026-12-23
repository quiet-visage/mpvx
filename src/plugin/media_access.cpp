#include "plugin/media_access.hpp"

#include "mpvx/library_source.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <span>
#include <system_error>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace {

[[nodiscard]] Result<wire::ReadResult> read_from(RangeReader& file, std::uint64_t offset, std::uint64_t length) {
    Result<wire::ReadResult> result(std::in_place);
    result->size = file.size();
    if (offset >= result->size) return result;
    std::string bytes(static_cast<std::size_t>(std::min(length, result->size - offset)), '\0');
    const auto n = file.read_at(offset, std::as_writable_bytes(std::span(bytes)));
    if (n) {
        result->data = base64(std::string_view(bytes).substr(0, *n));
    } else {
        result = fail(ErrorCode::Unavailable, "The video can't be read.");
    }
    return result;
}

// Takes one line off the front of `text`, without its end.
[[nodiscard]] std::string_view take_line(std::string_view& text) noexcept {
    const std::size_t end = text.find('\n');
    std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (line.ends_with('\r')) line.remove_suffix(1);
    return line;
}
[[nodiscard]] bool is_blank(std::string_view line) noexcept { return line.find_first_not_of(" \t") == std::string_view::npos; }

// "00:00:01,000 --> 00:00:02,000", possibly with a position after it
[[nodiscard]] bool is_srt_time(std::string_view line) noexcept {
    const std::size_t arrow = line.find("-->");
    if (arrow == std::string_view::npos) return false;
    const std::string_view from = line.substr(0, arrow);
    return from.contains(':') && from.find_first_of("0123456789") != std::string_view::npos &&
           from.find_first_not_of("0123456789:,. ") == std::string_view::npos;
}

} // namespace

std::string base64(std::string_view bytes) {
    std::string out((bytes.size() + 2) / 3 * 4 + 1, '\0');  // it writes a NUL too
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(bytes.data()),
                                  static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(std::max(n, 0)));
    return out;
}

bool looks_like_subtitles(std::string_view format, std::string_view text) noexcept {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    if (format == "vtt") {
        const std::string_view line = take_line(text);
        return line == "WEBVTT" || line.starts_with("WEBVTT ") || line.starts_with("WEBVTT\t");
    }
    std::string_view line;
    while (!text.empty() && is_blank(line)) line = take_line(text);
    if (format == "ass") return line.starts_with("[Script Info]");
    if (format != "srt") return false;
    const bool number = !is_blank(line) && line.find_first_not_of("0123456789 \t") == std::string_view::npos;
    return is_srt_time(number ? take_line(text) : line);
}

MediaAccess::MediaAccess(Open open, std::function<std::expected<fs::path, std::string>()> folder, Run read, Run post)
    : open_(std::move(open)), folder_(std::move(folder)), read_(std::move(read)), post_(std::move(post)) {}

void MediaAccess::read(std::uint64_t load, std::string path, std::uint64_t offset, std::uint64_t length,
                       std::function<void(Result<wire::ReadResult>)> answer) {
    used_ = true;
    read_([load, path = std::move(path), offset, length = std::min(length, kMaxRead), answer = std::move(answer), open = open_, file = file_, post = post_] {
        Result<wire::ReadResult> result;
        if (file->load != load || !file->reader) {
            *file = {};
            if (auto opened = open(path)) {
                *file = {load, std::move(*opened)};
            } else {
                result = std::unexpected(std::move(opened).error());
            }
        }
        if (file->reader) result = read_from(*file->reader, offset, length);
        post([answer, result = std::move(result)] { answer(result); });
    });
}

void MediaAccess::write_subtitles(std::string_view extension, std::string text, std::function<void(Result<fs::path>)> answer) {
    const auto folder = folder_();
    if (!folder) return answer(fail(ErrorCode::Internal, folder.error()));
    fs::path path = *folder / std::format("{}.{}", ++written_, extension);
    subtitles_.push_back(path);  // before it exists, so that closed() can't miss it
    read_([path = std::move(path), text = std::move(text), answer = std::move(answer), post = post_] {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        Result<fs::path> result(path);
        if (!out) result = fail(ErrorCode::Internal, "The subtitles can't be saved.");
        post([answer, result = std::move(result)] { answer(result); });
    });
}

void MediaAccess::closed() {
    if (!std::exchange(used_, false) && subtitles_.empty()) return;
    read_([file = file_, subtitles = std::exchange(subtitles_, {})] {
        *file = {};
        std::error_code ec;
        for (const fs::path& path : subtitles) fs::remove(path, ec);
    });
}

} // namespace mpvx::plugin
