#include "mpvx/media_meta.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <vector>

namespace mpvx {

namespace {

constexpr uint32_t fourcc(char a, char b, char c, char d) noexcept {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) | static_cast<uint32_t>(static_cast<uint8_t>(d));
}

char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool is_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

bool all_digits(std::string_view s) noexcept {
    return !s.empty() && std::ranges::all_of(s, is_digit);
}

int parse_int(std::string_view s) noexcept {
    int v = 0;
    for (char c : s) {
        if (!is_digit(c)) break;
        v = v * 10 + (c - '0');
        if (v > 100000) break;
    }
    return v;
}

bool starts_with(std::string_view s, std::string_view p) noexcept { return s.substr(0, p.size()) == p; }

int current_year() noexcept {
    const auto now = std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now());
    return static_cast<int>(std::chrono::year_month_day{now}.year());
}

bool is_year(std::string_view tok) noexcept {
    if (tok.size() != 4 || !all_digits(tok)) return false;
    const int y = parse_int(tok);
    return y >= 1900 && y <= current_year() + 1;
}

// Resolution token → badge hint ("2160p" → "4K"). Empty if not a resolution token.
std::string_view resolution_from_token(std::string_view t) noexcept {
    if (t == "4k" || t == "uhd" || t == "2160p" || t == "2160i") return "4K";
    if (t == "8k" || t == "4320p") return "8K";
    if (t == "1440p") return "1440p";
    if (t == "1080p" || t == "1080i") return "1080p";
    if (t == "720p") return "720p";
    if (t == "576p" || t == "576i" || t == "480p" || t == "480i" || t == "360p") return "SD";
    return {};
}

// Release / technical tokens that never belong in a display title (§10.3 rule 3).
// Strong tokens are unambiguous tags ("1080p", "x265", "WEB-DL", "DDP5.1"). Weak tokens are tags
// that are also ordinary words ("Proper", "Opus", "IMAX"); they only count as tags next to real
// release information, so "Mr. Holland's Opus" keeps its title (see parse_media_title).
enum class TokenKind : uint8_t { None, Weak, Strong };

// `t` is lower case. Hints are written only by Strong tokens that carry badge information.
TokenKind classify_token(std::string_view t, std::string& res_hint, VideoCodec& codec_hint) {
    if (t.empty()) return TokenKind::None;
    if (auto r = resolution_from_token(t); !r.empty()) {
        if (res_hint.empty()) res_hint = std::string(r);
        return TokenKind::Strong;
    }
    if (const VideoCodec c = codec_from_name(t); c != VideoCodec::Unknown) {
        if (codec_hint == VideoCodec::Unknown) codec_hint = c;
        return TokenKind::Strong;
    }
    static constexpr std::array<std::string_view, 27> kStrongWords = {
        "web-dl", "webdl", "webrip", "web-rip", "bluray", "blu-ray", "bdrip", "brrip", "bdremux",
        "hdtv", "dvdrip", "hdrip", "amzn", "dsnp", "atvp", "hmax", "hdr10", "hdr10+", "dovi", "10bit",
        "8bit", "12bit", "hevc10", "truehd", "xvid", "divx", "dolbyvision",
    };
    if (std::ranges::find(kStrongWords, t) != kStrongWords.end()) return TokenKind::Strong;
    static constexpr std::array<std::string_view, 7> kWeakWords = {
        "remux", "hdr", "proper", "repack", "internal", "atmos", "imax",
    };
    if (std::ranges::find(kWeakWords, t) != kWeakWords.end()) return TokenKind::Weak;

    // Audio tags. "ac3", "eac3", "ddp", "dd5", "dd2", "dd+" are never words. "aac", "dts", "flac"
    // and "opus" are strong only with a channel / variant suffix ("aac2.0", "dts-hd"); bare or
    // with a letters-only suffix they are weak ("Opus", "dtsx").
    struct AudioTag { std::string_view prefix; bool always_strong; };
    static constexpr std::array<AudioTag, 10> kAudio = {{
        {"eac3", true}, {"ac3", true}, {"ddp", true}, {"dd5", true}, {"dd2", true}, {"dd+", true},
        {"aac", false}, {"dts", false}, {"flac", false}, {"opus", false},
    }};
    for (const AudioTag& a : kAudio) {
        if (!starts_with(t, a.prefix)) continue;
        const std::string_view rest = t.substr(a.prefix.size());
        // "dts-hd", "ddp5.1", "aac2.0"; but not "dtsomething" words longer than a tag.
        if (rest.size() > 6 ||
            !std::ranges::all_of(rest, [](char c) { return is_digit(c) || c == '.' || c == '-' || is_alpha(c); })) {
            continue;
        }
        const bool marked = std::ranges::any_of(rest, [](char c) { return is_digit(c) || c == '-'; });
        return (a.always_strong || marked) ? TokenKind::Strong : TokenKind::Weak;
    }
    // "x265-GRP": the part before a hyphen decides.
    if (const auto dash = t.find('-'); dash != std::string_view::npos && dash > 0) {
        std::string tmp_res;
        VideoCodec tmp_codec = VideoCodec::Unknown;
        if (const TokenKind k = classify_token(t.substr(0, dash), tmp_res, tmp_codec); k != TokenKind::None) {
            if (res_hint.empty()) res_hint = tmp_res;
            if (codec_hint == VideoCodec::Unknown) codec_hint = tmp_codec;
            return k;
        }
    }
    return TokenKind::None;
}

struct EpisodeMarker {
    int season = 0;   // 0 = none
    int episode = 0;
    int consumed = 1; // tokens used by the marker
};

// Episode marker at tokens[i] (§10.3 rule 2): S02E05, 2x05, Episode 5, EP05, E05, " - 12 ".
bool match_episode(const std::vector<std::string>& tokens, std::size_t i, EpisodeMarker& m) {
    const std::string t = to_lower(tokens[i]);
    // SxxEyy (S01E01E02 takes the first episode)
    if (t.size() >= 4 && t[0] == 's' && is_digit(t[1])) {
        std::size_t p = 1;
        while (p < t.size() && is_digit(t[p]) && p < 3) ++p;
        if (p < t.size() && t[p] == 'e' && p + 1 < t.size() && is_digit(t[p + 1])) {
            const std::size_t e0 = p + 1;
            std::size_t e1 = e0;
            while (e1 < t.size() && is_digit(t[e1]) && e1 - e0 < 3) ++e1;
            const std::string_view tail = std::string_view(t).substr(e1);
            if (tail.empty() || tail[0] == 'e') {
                m = {parse_int(std::string_view(t).substr(1, p - 1)), parse_int(std::string_view(t).substr(e0, e1 - e0)), 1};
                return true;
            }
        }
    }
    // 1x02
    if (const auto x = t.find('x'); x != std::string::npos && x >= 1 && x <= 2 && all_digits(std::string_view(t).substr(0, x)) &&
        t.size() - x - 1 >= 2 && t.size() - x - 1 <= 3 && all_digits(std::string_view(t).substr(x + 1))) {
        m = {parse_int(std::string_view(t).substr(0, x)), parse_int(std::string_view(t).substr(x + 1)), 1};
        return true;
    }
    // "Episode 5" / "Ep 5"
    if ((t == "episode" || t == "ep") && i + 1 < tokens.size() && all_digits(tokens[i + 1]) && tokens[i + 1].size() <= 4) {
        m = {0, parse_int(tokens[i + 1]), 2};
        return true;
    }
    // EP05 / E05
    if ((starts_with(t, "ep") && t.size() >= 3 && t.size() <= 6 && all_digits(std::string_view(t).substr(2))) ||
        (t[0] == 'e' && t.size() >= 2 && t.size() <= 5 && all_digits(std::string_view(t).substr(1)))) {
        m = {0, parse_int(std::string_view(t).substr(t[1] == 'p' ? 2 : 1)), 1};
        return true;
    }
    // Anime: "Show - 12"
    if (t == "-" && i > 0 && i + 1 < tokens.size() && all_digits(tokens[i + 1]) && tokens[i + 1].size() <= 4 &&
        !is_year(tokens[i + 1])) {
        m = {0, parse_int(tokens[i + 1]), 2};
        return true;
    }
    return false;
}

// Separator normalization like normalize_video_title (library.cpp): '_' and '.' become spaces,
// except short decimals such as "2.5" (but not "2049.2160p").
std::string normalize_separators(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        bool space = false;
        if (c == '_' || c == ' ' || c == '\t') {
            space = true;
        } else if (c == '.') {
            const bool left_digit = i > 0 && is_digit(s[i - 1]);
            const bool right_digit = i + 1 < s.size() && is_digit(s[i + 1]);
            const bool right_is_alpha = i + 2 < s.size() && is_alpha(s[i + 2]);
            const bool four_digit = i >= 4 && is_digit(s[i - 2]) && is_digit(s[i - 3]) && is_digit(s[i - 4]);
            // A decimal point only inside a pure number: "2.5" stays, but "S01E03.1080p" and
            // "DDP5.1" split, because the token left of the dot is not all digits.
            std::size_t t0 = i;
            while (t0 > 0 && s[t0 - 1] != '.' && s[t0 - 1] != '_' && s[t0 - 1] != ' ' && s[t0 - 1] != '\t') --t0;
            const bool left_is_number = t0 < i && std::ranges::all_of(s.substr(t0, i - t0), is_digit);
            space = !left_digit || !right_digit || four_digit || right_is_alpha || !left_is_number;
        }
        if (space) {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::vector<std::string> split_tokens(std::string_view s) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') ++i;
        std::size_t j = i;
        while (j < s.size() && s[j] != ' ') ++j;
        if (j > i) tokens.emplace_back(s.substr(i, j - i));
        i = j;
    }
    return tokens;
}

std::string join(const std::vector<std::string>& tokens, std::size_t from, std::size_t to) {
    std::string out;
    for (std::size_t k = from; k < to && k < tokens.size(); ++k) {
        if (!out.empty()) out.push_back(' ');
        out += tokens[k];
    }
    return out;
}

// sRGB ↔ OKLab (Björn Ottosson's reference matrices).
float srgb_to_linear(float c) noexcept { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float linear_to_srgb(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}
struct Lab { float L, a, b; };
Lab to_oklab(float r, float g, float b) noexcept {
    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return {0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
            1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
            0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s};
}
void from_oklab(Lab c, float& r, float& g, float& b) noexcept {
    const float l = std::pow(c.L + 0.3963377774f * c.a + 0.2158037573f * c.b, 3.0f);
    const float m = std::pow(c.L - 0.1055613458f * c.a - 0.0638541728f * c.b, 3.0f);
    const float s = std::pow(c.L - 0.0894841775f * c.a - 1.2914855480f * c.b, 3.0f);
    r = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    b = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
}

float smoothstep(float e0, float e1, float x) noexcept {
    if (e1 <= e0) return x >= e1 ? 1.0f : 0.0f;
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

} // namespace

VideoCodec codec_from_fourcc(uint32_t f) noexcept {
    switch (f) {
    case fourcc('a', 'v', 'c', '1'): case fourcc('a', 'v', 'c', '3'): return VideoCodec::H264;
    case fourcc('h', 'v', 'c', '1'): case fourcc('h', 'e', 'v', '1'): case fourcc('d', 'v', 'h', '1'):
    case fourcc('d', 'v', 'h', 'e'): return VideoCodec::Hevc;
    case fourcc('a', 'v', '0', '1'): return VideoCodec::Av1;
    case fourcc('v', 'p', '0', '9'): return VideoCodec::Vp9;
    case fourcc('v', 'p', '0', '8'): return VideoCodec::Vp8;
    case fourcc('m', 'p', '4', 'v'): return VideoCodec::Mpeg4;
    case fourcc('a', 'p', 'c', 'n'): case fourcc('a', 'p', 'c', 'h'): case fourcc('a', 'p', 'c', 's'):
    case fourcc('a', 'p', 'c', 'o'): case fourcc('a', 'p', '4', 'h'): return VideoCodec::ProRes;
    default: return VideoCodec::Unknown;
    }
}

VideoCodec codec_from_mkv_codec_id(std::string_view id) noexcept {
    if (starts_with(id, "V_MPEG4/ISO/AVC")) return VideoCodec::H264;
    if (starts_with(id, "V_MPEGH/ISO/HEVC")) return VideoCodec::Hevc;
    if (starts_with(id, "V_AV1")) return VideoCodec::Av1;
    if (starts_with(id, "V_VP9")) return VideoCodec::Vp9;
    if (starts_with(id, "V_VP8")) return VideoCodec::Vp8;
    if (starts_with(id, "V_MPEG4/")) return VideoCodec::Mpeg4;
    if (starts_with(id, "V_MPEG2") || starts_with(id, "V_MPEG1")) return VideoCodec::Mpeg2;
    if (starts_with(id, "V_PRORES")) return VideoCodec::ProRes;
    if (starts_with(id, "V_THEORA")) return VideoCodec::Theora;
    if (starts_with(id, "V_MS/VFW/FOURCC")) return VideoCodec::Unknown;
    return VideoCodec::Unknown;
}

VideoCodec codec_from_name(std::string_view name) noexcept {
    std::array<char, 16> buf{};
    if (name.size() >= buf.size()) return VideoCodec::Unknown;
    for (std::size_t i = 0; i < name.size(); ++i) buf[i] = lower(name[i]);
    const std::string_view n(buf.data(), name.size());
    if (n == "h264" || n == "x264" || n == "avc" || n == "avc1" || n == "h.264") return VideoCodec::H264;
    if (n == "hevc" || n == "h265" || n == "x265" || n == "h.265" || n == "hevc10") return VideoCodec::Hevc;
    if (n == "av1" || n == "libdav1d" || n == "libaom-av1") return VideoCodec::Av1;
    if (n == "vp9") return VideoCodec::Vp9;
    if (n == "vp8") return VideoCodec::Vp8;
    if (n == "mpeg4" || n == "xvid" || n == "divx") return VideoCodec::Mpeg4;
    if (n == "mpeg2video" || n == "mpeg2") return VideoCodec::Mpeg2;
    if (n == "prores") return VideoCodec::ProRes;
    if (n == "vc1" || n == "wmv3") return VideoCodec::Vc1;
    if (n == "theora") return VideoCodec::Theora;
    return VideoCodec::Unknown;
}

std::string_view codec_label(VideoCodec c) noexcept {
    switch (c) {
    case VideoCodec::H264: return "H.264";
    case VideoCodec::Hevc: return "HEVC";
    case VideoCodec::Av1: return "AV1";
    case VideoCodec::Vp9: return "VP9";
    case VideoCodec::Vp8: return "VP8";
    case VideoCodec::Mpeg4: return "MPEG-4";
    case VideoCodec::Mpeg2: return "MPEG-2";
    case VideoCodec::ProRes: return "ProRes";
    case VideoCodec::Vc1: return "VC-1";
    case VideoCodec::Theora: return "Theora";
    case VideoCodec::Unknown: break;
    }
    return {};
}

std::string_view resolution_label(uint32_t width, uint32_t height) noexcept {
    if (width == 0 || height == 0) return {};
    // Short side, lifted for ultrawide crops: 3840×1600 → 2160 (4K); portrait 1080×1920 → 1080.
    const uint32_t lo = std::min(width, height);
    const uint32_t hi = std::max(width, height);
    const uint32_t eff = std::max(lo, static_cast<uint32_t>(static_cast<uint64_t>(hi) * 9 / 16));
    if (eff >= 4000) return "8K";
    if (eff >= 2000) return "4K";
    if (eff >= 1400) return "1440p";
    if (eff >= 1000) return "1080p";
    if (eff >= 700) return "720p";
    return "SD";
}

ParsedTitle parse_media_title(std::string_view filename) {
    ParsedTitle out;

    // 1. Extension (1..5 alphanumerics after the last dot).
    if (const auto dot = filename.rfind('.'); dot != std::string_view::npos && dot > 0) {
        const std::string_view ext = filename.substr(dot + 1);
        if (!ext.empty() && ext.size() <= 5 && std::ranges::all_of(ext, [](char c) { return is_alpha(c) || is_digit(c); })) {
            filename = filename.substr(0, dot);
        }
    }

    // 2. Bracket groups: [...] and {...} are release groups / hashes; (...) keeps plain text but
    //    yields a year or drops technical content.
    std::string flat;
    flat.reserve(filename.size());
    for (std::size_t i = 0; i < filename.size(); ++i) {
        const char c = filename[i];
        if (c == '[' || c == '{' || c == '(') {
            const char close = c == '[' ? ']' : c == '{' ? '}' : ')';
            const auto end = filename.find(close, i + 1);
            if (end == std::string_view::npos) { flat.push_back(' '); continue; }
            const std::string_view inner = filename.substr(i + 1, end - i - 1);
            if (c == '(') {
                const std::string norm = normalize_separators(inner);
                const auto inner_tokens = split_tokens(norm);
                // Technical if it holds a strong tag, or only weak ones: "(1080p x265)", "(PROPER)".
                bool any_strong = false;
                bool all_weak = !inner_tokens.empty();
                for (const auto& t : inner_tokens) {
                    const TokenKind k = classify_token(to_lower(t), out.resolution_hint, out.codec_hint);
                    any_strong = any_strong || k == TokenKind::Strong;
                    all_weak = all_weak && k == TokenKind::Weak;
                }
                const bool tech = any_strong || all_weak;
                if (inner_tokens.size() == 1 && is_year(inner_tokens[0])) {
                    out.year = parse_int(inner_tokens[0]);
                } else if (!tech) {
                    flat.push_back(' ');
                    flat.append(inner);
                }
            } else {
                // Release-group brackets may still carry resolution / codec hints: "[1080p]".
                for (const auto& t : split_tokens(normalize_separators(inner))) (void)classify_token(to_lower(t), out.resolution_hint, out.codec_hint);
            }
            flat.push_back(' ');
            i = end;
            continue;
        }
        flat.push_back(c);
    }

    // 3. Tokens.
    const std::string normalized = normalize_separators(flat);
    std::vector<std::string> tokens = split_tokens(normalized);
    // "H 264" (from "H.264") → one codec token.
    for (std::size_t k = 0; k + 1 < tokens.size(); ++k) {
        if ((tokens[k] == "H" || tokens[k] == "h") && (tokens[k + 1] == "264" || tokens[k + 1] == "265")) {
            tokens[k] = "h" + tokens[k + 1];
            tokens.erase(tokens.begin() + static_cast<std::ptrdiff_t>(k) + 1);
        }
    }

    // 4. Episode marker and the first technical token.
    std::size_t marker = tokens.size();
    EpisodeMarker ep;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        if (match_episode(tokens, k, ep)) { marker = k; break; }
    }
    std::vector<TokenKind> kind(tokens.size(), TokenKind::None);
    for (std::size_t k = 0; k < tokens.size(); ++k) kind[k] = classify_token(to_lower(tokens[k]), out.resolution_hint, out.codec_hint);
    // A weak token is a tag only next to real release information: after a strong tag or a year
    // (not as the first word), or inside a run of tags that holds a strong one
    // ("Movie.REPACK.1080p"). Otherwise it is a title word ("The Proper Way"). The episode
    // marker does not anchor: episode titles follow it ("S01E03 Internal Affairs").
    std::vector<bool> tech(tokens.size(), false);
    bool anchored = false;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        if (kind[k] == TokenKind::Strong) {
            tech[k] = true;
        } else if (kind[k] == TokenKind::Weak) {
            bool run_has_strong = false;
            for (std::size_t j = k; j < tokens.size() && kind[j] != TokenKind::None && !run_has_strong; ++j) {
                run_has_strong = kind[j] == TokenKind::Strong;
            }
            for (std::size_t j = k; j > 0 && kind[j - 1] != TokenKind::None && !run_has_strong; --j) {
                run_has_strong = kind[j - 1] == TokenKind::Strong;
            }
            tech[k] = anchored || run_has_strong;
        }
        if (kind[k] == TokenKind::Strong || (k >= 1 && is_year(tokens[k]))) anchored = true;
    }

    auto show_end = [&](std::size_t limit) {
        std::size_t e = 0;
        while (e < limit && !tech[e]) ++e;
        return e;
    };
    std::size_t s_end = show_end(marker);
    while (s_end > 0 && tokens[s_end - 1] == "-") --s_end;

    if (marker < tokens.size()) {
        std::size_t t0 = marker + static_cast<std::size_t>(ep.consumed);
        while (t0 < tokens.size() && tokens[t0] == "-") ++t0;
        std::size_t t1 = t0;
        while (t1 < tokens.size() && !tech[t1]) ++t1;
        while (t1 > t0 && tokens[t1 - 1] == "-") --t1;
        out.episode_title = join(tokens, t0, t1);
        // Compact code so it reads cleanly inside a " · " joined subline (S01E03, E12).
        out.episode_label = ep.season > 0 ? std::format("S{:02}E{:02}", ep.season, ep.episode) : std::format("E{:02}", ep.episode);
    }

    // 5. Trailing year after a show prefix: "Dune Part Two 2024" → year 2024.
    if (s_end >= 2 && is_year(tokens[s_end - 1])) {
        if (out.year == 0) out.year = parse_int(tokens[s_end - 1]);
        --s_end;
    }
    out.show = join(tokens, 0, s_end);

    // 6. Fallback: nothing left → today's separator-normalized name.
    if (out.show.empty()) {
        out.show = normalized.empty() ? std::string(filename) : normalized;
        out.episode_label.clear();
        out.episode_title.clear();
    }
    return out;
}

std::string episode_line(const ParsedTitle& t) {
    if (t.episode_label.empty()) return {};
    if (t.episode_title.empty()) return t.episode_label;
    return t.episode_label + " · " + t.episode_title;
}

uint32_t compute_ambient_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, std::size_t stride_px) noexcept {
    if (rgba == nullptr || width == 0 || height == 0) return kAmbientNeutral << 24;
    constexpr uint32_t kGx = 32;
    constexpr uint32_t kGy = 18;
    double wl = 0.0, wa = 0.0, wb = 0.0, wsum = 0.0;
    for (uint32_t gy = 0; gy < kGy; ++gy) {
        const uint32_t y = std::min(height - 1, (2 * gy + 1) * height / (2 * kGy));
        for (uint32_t gx = 0; gx < kGx; ++gx) {
            const uint32_t x = std::min(width - 1, (2 * gx + 1) * width / (2 * kGx));
            const uint8_t* p = rgba + (static_cast<std::size_t>(y) * stride_px + x) * 4;
            const Lab c = to_oklab(srgb_to_linear(p[0] / 255.0f), srgb_to_linear(p[1] / 255.0f), srgb_to_linear(p[2] / 255.0f));
            const float chroma = std::sqrt(c.a * c.a + c.b * c.b);
            // Saturated mid-tones win; black bars and blown highlights barely count (§6.1).
            const float w = chroma * std::max(0.0f, 1.0f - std::abs(c.L - 0.6f));
            const double wd = static_cast<double>(w);
            wl += wd * static_cast<double>(c.L);
            wa += wd * static_cast<double>(c.a);
            wb += wd * static_cast<double>(c.b);
            wsum += wd;
        }
    }
    if (wsum / static_cast<double>(kGx * kGy) < 0.004) return kAmbientNeutral << 24;  // grayscale frame
    Lab avg{static_cast<float>(wl / wsum), static_cast<float>(wa / wsum), static_cast<float>(wb / wsum)};
    avg.L = std::clamp(avg.L, 0.45f, 0.70f);
    const float chroma = std::sqrt(avg.a * avg.a + avg.b * avg.b);
    if (chroma > 0.14f) {
        avg.a *= 0.14f / chroma;
        avg.b *= 0.14f / chroma;
    }
    float r, g, b;
    from_oklab(avg, r, g, b);
    const auto to8 = [](float v) { return static_cast<uint32_t>(std::lround(linear_to_srgb(v) * 255.0f)); };
    return to8(r) | (to8(g) << 8) | (to8(b) << 16) | (kAmbientValid << 24);
}

void compute_bleed(const uint8_t* rgba, uint32_t width, uint32_t height, std::size_t stride_px,
                   uint8_t* out) noexcept {
    constexpr uint32_t W = kBleedGridWidth;
    constexpr uint32_t H = kBleedGridHeight;
    std::array<float, W * H * 3> buf{};
    if (rgba == nullptr || width == 0 || height == 0) {
        std::fill_n(out, kBleedWidth * kBleedHeight * 4, uint8_t{0});
        return;
    }
    // 1. Box downsample in linear light.
    for (uint32_t by = 0; by < H; ++by) {
        const uint32_t y0 = by * height / H;
        const uint32_t y1 = std::max(y0 + 1, (by + 1) * height / H);
        for (uint32_t bx = 0; bx < W; ++bx) {
            const uint32_t x0 = bx * width / W;
            const uint32_t x1 = std::max(x0 + 1, (bx + 1) * width / W);
            float r = 0.0f, g = 0.0f, b = 0.0f;
            uint32_t n = 0;
            for (uint32_t y = y0; y < y1 && y < height; y += 2) {
                const uint8_t* row = rgba + static_cast<std::size_t>(y) * stride_px * 4;
                for (uint32_t x = x0; x < x1 && x < width; x += 2) {
                    r += srgb_to_linear(row[x * 4] / 255.0f);
                    g += srgb_to_linear(row[x * 4 + 1] / 255.0f);
                    b += srgb_to_linear(row[x * 4 + 2] / 255.0f);
                    ++n;
                }
            }
            float* c = &buf[(by * W + bx) * 3];
            c[0] = r / static_cast<float>(std::max(n, 1u));
            c[1] = g / static_cast<float>(std::max(n, 1u));
            c[2] = b / static_cast<float>(std::max(n, 1u));
        }
    }
    // 2. Separable Gaussian [1 4 6 4 1]/16, two passes each way (edges clamped).
    std::array<float, W * H * 3> tmp{};
    constexpr float k[5] = {1.0f / 16, 4.0f / 16, 6.0f / 16, 4.0f / 16, 1.0f / 16};
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x)
                for (int ch = 0; ch < 3; ++ch) {
                    float acc = 0.0f;
                    for (int t = -2; t <= 2; ++t) {
                        const int xx = std::clamp(static_cast<int>(x) + t, 0, static_cast<int>(W) - 1);
                        acc += k[t + 2] * buf[(y * W + static_cast<uint32_t>(xx)) * 3 + static_cast<uint32_t>(ch)];
                    }
                    tmp[(y * W + x) * 3 + static_cast<uint32_t>(ch)] = acc;
                }
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x)
                for (int ch = 0; ch < 3; ++ch) {
                    float acc = 0.0f;
                    for (int t = -2; t <= 2; ++t) {
                        const int yy = std::clamp(static_cast<int>(y) + t, 0, static_cast<int>(H) - 1);
                        acc += k[t + 2] * tmp[(static_cast<uint32_t>(yy) * W + x) * 3 + static_cast<uint32_t>(ch)];
                    }
                    buf[(y * W + x) * 3 + static_cast<uint32_t>(ch)] = acc;
                }
    }
    // 3. Vibrancy lift in OKLab (on the grid), kept in linear light.
    for (uint32_t i = 0; i < W * H; ++i) {
        Lab c = to_oklab(buf[i * 3], buf[i * 3 + 1], buf[i * 3 + 2]);
        c.L = std::clamp(c.L, 0.32f, 0.65f);
        c.a *= 1.4f;
        c.b *= 1.4f;
        const float chroma = std::sqrt(c.a * c.a + c.b * c.b);
        if (chroma > 0.22f) {
            c.a *= 0.22f / chroma;
            c.b *= 0.22f / chroma;
        }
        from_oklab(c, buf[i * 3], buf[i * 3 + 1], buf[i * 3 + 2]);
    }
    // 4. Bilinear upsample to the output size (cell centres aligned), then sRGB.
    constexpr uint32_t OW = kBleedWidth;
    constexpr uint32_t OH = kBleedHeight;
    for (uint32_t oy = 0; oy < OH; ++oy) {
        const float fy = std::clamp((static_cast<float>(oy) + 0.5f) * H / OH - 0.5f, 0.0f, static_cast<float>(H - 1));
        const uint32_t y0 = static_cast<uint32_t>(fy);
        const uint32_t y1 = std::min(y0 + 1, H - 1);
        const float ty = fy - static_cast<float>(y0);
        for (uint32_t ox = 0; ox < OW; ++ox) {
            const float fx = std::clamp((static_cast<float>(ox) + 0.5f) * W / OW - 0.5f, 0.0f, static_cast<float>(W - 1));
            const uint32_t x0 = static_cast<uint32_t>(fx);
            const uint32_t x1 = std::min(x0 + 1, W - 1);
            const float tx = fx - static_cast<float>(x0);
            uint8_t* o = out + (static_cast<std::size_t>(oy) * OW + ox) * 4;
            for (uint32_t ch = 0; ch < 3; ++ch) {
                const float top = buf[(y0 * W + x0) * 3 + ch] * (1 - tx) + buf[(y0 * W + x1) * 3 + ch] * tx;
                const float bot = buf[(y1 * W + x0) * 3 + ch] * (1 - tx) + buf[(y1 * W + x1) * 3 + ch] * tx;
                o[ch] = static_cast<uint8_t>(std::lround(linear_to_srgb(top * (1 - ty) + bot * ty) * 255.0f));
            }
            o[3] = 255;
        }
    }
}

void apply_edge_feather(uint8_t* rgba, uint32_t width, uint32_t height, std::size_t stride_px,
                        float left, float right, float top, float bottom) noexcept {
    if (rgba == nullptr || width < 2 || height < 2) return;
    std::vector<float> fx(width);
    for (uint32_t x = 0; x < width; ++x) {
        const float u = static_cast<float>(x) / static_cast<float>(width - 1);
        fx[x] = (left > 0.0f ? smoothstep(0.0f, left, u) : 1.0f) * (right > 0.0f ? smoothstep(0.0f, right, 1.0f - u) : 1.0f);
    }
    for (uint32_t y = 0; y < height; ++y) {
        const float v = static_cast<float>(y) / static_cast<float>(height - 1);
        const float fy = (top > 0.0f ? smoothstep(0.0f, top, v) : 1.0f) * (bottom > 0.0f ? smoothstep(0.0f, bottom, 1.0f - v) : 1.0f);
        uint8_t* row = rgba + static_cast<std::size_t>(y) * stride_px * 4;
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t& a = row[x * 4 + 3];
            a = static_cast<uint8_t>(std::lround(static_cast<float>(a) * fx[x] * fy));
        }
    }
}

} // namespace mpvx
