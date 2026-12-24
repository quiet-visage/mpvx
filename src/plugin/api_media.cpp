// The playing video itself (docs/plugin-system-spec.md §10.6, §10.7).
#include "plugin/api.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/player.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr std::size_t kMaxTitle = 200;  // bytes

void read(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ReadParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (p->length == 0) return call.reply(fail(ErrorCode::InvalidParams, "\"length\" starts at 1."));
    if (const auto r = check_open(c, p->load); !r) return call.reply(std::unexpected(r.error()));
    if (call.usage->reads + call.unread >= kMaxReads) return call.reply(fail(ErrorCode::NotNow, std::format("Only {} reads at a time.", kMaxReads)));
    ++call.usage->reads;
    c.media.read(p->load, c.watch.state().path, p->offset, p->length,
                 [usage = call.usage, reply = std::move(call.reply)](const Result<wire::ReadResult>& r) {
                     --usage->reads;
                     r ? reply(wire::encode(*r)) : reply(std::unexpected(r.error()));
                 });
}

// RFC 5646 or ISO 639: letters, digits and "-".
[[nodiscard]] bool is_language(std::string_view s) noexcept {
    return !s.empty() && s.size() <= 35 && std::ranges::all_of(s, [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-';
    });
}
[[nodiscard]] bool is_one_line(std::string_view s) noexcept {
    return std::ranges::none_of(s, [](char ch) { return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F; });
}

void add_subtitles(ApiContext& c, Call call) {
    auto p = wire::decode<wire::AddSubtitlesParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto invalid = [&](std::string text) { call.reply(fail(ErrorCode::InvalidParams, std::move(text))); };
    if (p->format != "srt" && p->format != "vtt" && p->format != "ass") return invalid("\"format\" is srt, vtt or ass.");
    if (p->title.empty() || p->title.size() > kMaxTitle || !is_one_line(p->title)) return invalid(std::format("\"title\" is one line of at most {} bytes.", kMaxTitle));
    if (p->language && !is_language(*p->language)) return invalid("\"language\" is a code such as \"eng\" or \"pt-BR\".");
    if (!looks_like_subtitles(p->format, p->text)) return invalid(std::format("\"text\" doesn't start like subtitles in the format {}.", p->format));
    if (const auto r = check_open(c, p->load); !r) return call.reply(std::unexpected(r.error()));

    Usage& used = *call.usage;
    if (std::exchange(used.subtitles_load, p->load) != p->load) used.subtitles = 0;
    if (used.subtitles >= kMaxSubtitles) return call.reply(fail(ErrorCode::NotNow, std::format("Only {} tracks for each video.", kMaxSubtitles)));
    ++used.subtitles;
    NewSubtitles track{{}, std::format("{} · {}", p->title, call.name), p->language.value_or(""), p->select.value_or(false)};
    c.media.write_subtitles(p->format, std::move(p->text),
                            [&c, load = p->load, track = std::move(track), reply = std::move(call.reply)](const Result<std::filesystem::path>& file) mutable {
                                if (!file) return reply(std::unexpected(file.error()));
                                Result<void> r = fail(ErrorCode::Unavailable, "mpvx is closing");
                                (void)c.with_app([&] {
                                    r = check_open(c, load);  // it may be another one by now
                                    track.path = file->string();
                                    if (r) c.app.add_subtitles(std::move(track));
                                });
                                r ? reply(Json("null")) : reply(std::unexpected(r.error()));
                            });
}

} // namespace

std::span<const Method> media_methods() {
    static const std::array methods{
        Method{"player.read", {Permission::PlayerReadFile}, read},
        Method{"player.add_subtitles", {Permission::PlayerAddSubtitles}, add_subtitles},
    };
    return methods;
}

} // namespace mpvx::plugin
