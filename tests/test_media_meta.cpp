// Title distillation, technical metadata and ambient color
// (docs/glass-visual-language-ui-spec.md §6.1, §9.2, §10.3, §10.4, §17).

#include "mpvx/media_meta.hpp"

#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using mpvx::parse_media_title;

TEST_CASE("Title distillation: spec §10.3 vectors", "[media-meta]") {
    struct Case { const char* in; const char* show; const char* ep; int year; };
    const Case cases[] = {
        {"Blade.Runner.2049.2160p.mkv", "Blade Runner 2049", "", 0},  // 2049 is not a release year
        {"The.Expanse.S02E05.Home.1080p.WEB-DL.x265-GRP.mkv", "The Expanse", "S02E05", 0},
        {"Slow Horses S01E03.1080p.mkv", "Slow Horses", "S01E03", 0},  // ".1080p" must not stick to the marker
        {"Slow.Horses.S01E03.1080p.mkv", "Slow Horses", "S01E03", 0},
        {"[SubsPlease] Frieren - 12 (1080p) [A1B2C3D4].mkv", "Frieren", "E12", 0},
        {"Dune.Part.Two.2024.UHD.BluRay.REMUX.HDR.DDP5.1.mkv", "Dune Part Two", "", 2024},  // "DDP5.1" splits
        {"Dune.Part.Two.2024.UHD.BluRay.REMUX.HDR.mkv", "Dune Part Two", "", 2024},
        {"01_Introduction_to_C++26.mp4", "01 Introduction to C++26", "", 0},
        {"Version.2.5_Release.webm", "Version 2.5 Release", "", 0},
    };
    for (const Case& c : cases) {
        INFO(c.in);
        const auto t = parse_media_title(c.in);
        CHECK(t.show == c.show);
        CHECK(t.episode_label == c.ep);
        CHECK(t.year == c.year);
    }
}

TEST_CASE("Title distillation keeps episode titles and badge hints", "[media-meta]") {
    const auto expanse = parse_media_title("The.Expanse.S02E05.Home.1080p.WEB-DL.x265-GRP.mkv");
    CHECK(expanse.episode_title == "Home");
    CHECK(mpvx::episode_line(expanse) == "S02E05 · Home");
    CHECK(expanse.resolution_hint == "1080p");
    CHECK(expanse.codec_hint == mpvx::VideoCodec::Hevc);

    const auto office = parse_media_title("The Office (US) - 3x05 - Initiation.mkv");
    CHECK(office.episode_label == "S03E05");
    CHECK(office.episode_title == "Initiation");

    const auto spidey = parse_media_title("Spider-Man.No.Way.Home.2021.1080p.H.264.mkv");
    CHECK(spidey.show == "Spider-Man No Way Home");  // hyphenated words survive
    CHECK(spidey.year == 2021);
    CHECK(spidey.codec_hint == mpvx::VideoCodec::H264);

    CHECK(parse_media_title("Charlotte's Web (2006).mp4").show == "Charlotte's Web");  // "Web" is not a source tag
    CHECK(parse_media_title("Blade.Runner.2049.2160p.mkv").resolution_hint == "4K");
}

TEST_CASE("Title distillation keeps ordinary words that double as release tags", "[media-meta]") {
    const auto opus = parse_media_title("Mr. Holland's Opus (1995).mkv");
    CHECK(opus.show == "Mr Holland's Opus");
    CHECK(opus.year == 1995);
    CHECK(parse_media_title("The Proper Way.mkv").show == "The Proper Way");
    CHECK(parse_media_title("Imax Hubble.mp4").show == "Imax Hubble");
    CHECK(parse_media_title("Internal Affairs (1990).mkv").show == "Internal Affairs");
    CHECK(parse_media_title("Show.S01E03.Internal.Affairs.1080p.mkv").episode_title == "Internal Affairs");

    // Next to real release information the same words are still tags.
    const auto proper = parse_media_title("Movie.2020.PROPER.1080p.mkv");
    CHECK(proper.show == "Movie");
    CHECK(proper.year == 2020);
    CHECK(parse_media_title("Movie.2020.PROPER.mkv").show == "Movie");
    CHECK(parse_media_title("Movie.REPACK.1080p.x264.mkv").show == "Movie");
    CHECK(parse_media_title("Movie (PROPER).mkv").show == "Movie");
    CHECK(parse_media_title("Movie.DTS-HD.mkv").show == "Movie");
}

TEST_CASE("Title distillation falls back to the normalized name", "[media-meta]") {
    CHECK(parse_media_title("movie.mp4").show == "movie");
    CHECK_FALSE(parse_media_title("S01E01.mkv").show.empty());
}

TEST_CASE("Codec and resolution badge labels", "[media-meta]") {
    using mpvx::VideoCodec;
    CHECK(mpvx::codec_from_mkv_codec_id("V_MPEGH/ISO/HEVC") == VideoCodec::Hevc);
    CHECK(mpvx::codec_from_mkv_codec_id("V_MPEG4/ISO/AVC") == VideoCodec::H264);
    CHECK(mpvx::codec_from_mkv_codec_id("V_AV1") == VideoCodec::Av1);
    CHECK(mpvx::codec_from_fourcc(0x68766331u /* hvc1 */) == VideoCodec::Hevc);
    CHECK(mpvx::codec_from_fourcc(0x61766331u /* avc1 */) == VideoCodec::H264);
    CHECK(mpvx::codec_from_name("hevc") == VideoCodec::Hevc);
    CHECK(mpvx::codec_label(VideoCodec::H264) == "H.264");
    CHECK(mpvx::codec_label(VideoCodec::Unknown).empty());

    CHECK(mpvx::resolution_label(3840, 2160) == "4K");
    CHECK(mpvx::resolution_label(3840, 1600) == "4K");   // ultrawide crop
    CHECK(mpvx::resolution_label(1080, 1920) == "1080p"); // portrait
    CHECK(mpvx::resolution_label(1280, 720) == "720p");
    CHECK(mpvx::resolution_label(640, 480) == "SD");
    CHECK(mpvx::resolution_label(0, 0).empty());
}

TEST_CASE("Codec packs into media index flags without touching the thumbnail bit", "[media-meta]") {
    const uint32_t flags = mpvx::with_codec_flags(1u, mpvx::VideoCodec::Av1);
    CHECK((flags & 1u) == 1u);
    CHECK(mpvx::codec_from_index_flags(flags) == mpvx::VideoCodec::Av1);
    CHECK(mpvx::codec_from_index_flags(1u) == mpvx::VideoCodec::Unknown);  // legacy record
}

namespace {
std::vector<uint8_t> solid(uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < px.size(); i += 4) {
        px[i] = r; px[i + 1] = g; px[i + 2] = b; px[i + 3] = 255;
    }
    return px;
}
} // namespace

TEST_CASE("Ambient color: saturated frame, grayscale, letterbox", "[media-meta][ambient]") {
    auto red = solid(320, 180, 200, 40, 40);
    const uint32_t a = mpvx::compute_ambient_rgba(red.data(), 320, 180, 320);
    CHECK(mpvx::ambient_state(a) == mpvx::kAmbientValid);
    CHECK((a & 0xFF) > ((a >> 8) & 0xFF));   // stays red-dominant
    CHECK((a & 0xFF) > ((a >> 16) & 0xFF));

    auto gray = solid(320, 180, 128, 128, 128);
    CHECK(mpvx::ambient_state(mpvx::compute_ambient_rgba(gray.data(), 320, 180, 320)) == mpvx::kAmbientNeutral);

    // Black letterbox bars (top and bottom 25%) do not change the hue.
    auto boxed = solid(320, 180, 200, 40, 40);
    for (uint32_t y = 0; y < 180; ++y) {
        if (y >= 45 && y < 135) continue;
        for (uint32_t x = 0; x < 320; ++x) {
            uint8_t* p = boxed.data() + (static_cast<size_t>(y) * 320 + x) * 4;
            p[0] = p[1] = p[2] = 0;
        }
    }
    const uint32_t b = mpvx::compute_ambient_rgba(boxed.data(), 320, 180, 320);
    CHECK(mpvx::ambient_state(b) == mpvx::kAmbientValid);
    CHECK((b & 0xFFFFFF) == (a & 0xFFFFFF));
}

TEST_CASE("Spatial bleed lifts dark frames and keeps their color map (§6)", "[media-meta][ambient]") {
    // A moody frame: very dark cool left half, very dark warm right half.
    std::vector<uint8_t> px(320 * 180 * 4);
    for (uint32_t y = 0; y < 180; ++y)
        for (uint32_t x = 0; x < 320; ++x) {
            uint8_t* p = px.data() + (static_cast<size_t>(y) * 320 + x) * 4;
            const bool warm = x >= 160;
            p[0] = warm ? 40 : 8;
            p[1] = warm ? 28 : 14;
            p[2] = warm ? 6 : 30;
            p[3] = 255;
        }
    std::vector<uint8_t> out(mpvx::kBleedWidth * mpvx::kBleedHeight * 4);
    mpvx::compute_bleed(px.data(), 320, 180, 320, out.data());
    auto at = [&](uint32_t x, uint32_t y) { return out.data() + (static_cast<size_t>(y) * mpvx::kBleedWidth + x) * 4; };
    const uint8_t* left = at(mpvx::kBleedWidth / 16, mpvx::kBleedHeight / 2);
    const uint8_t* right = at(mpvx::kBleedWidth - 1 - mpvx::kBleedWidth / 16, mpvx::kBleedHeight / 2);
    CHECK(std::max({left[0], left[1], left[2]}) > 60);    // lifted well above the source (≤ 40)
    CHECK(std::max({right[0], right[1], right[2]}) > 60);
    CHECK(left[2] > left[0]);                              // cool stays cool
    CHECK(right[0] > right[2]);                            // warm stays warm
    CHECK(left[3] == 255);
}

TEST_CASE("Edge feather fades only the requested edges", "[media-meta][hero]") {
    constexpr uint32_t w = 128, h = 54;
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4, 255);
    mpvx::apply_edge_feather(px.data(), w, h, w, 0.30f, 0.0f, 0.0f, 0.38f);
    auto alpha = [&](uint32_t x, uint32_t y) { return px[(static_cast<size_t>(y) * w + x) * 4 + 3]; };
    CHECK(alpha(0, 10) == 0);              // left edge feathered
    CHECK(alpha(w / 2, h - 1) == 0);       // bottom edge feathered
    CHECK(alpha(w - 1, 0) == 255);         // top-right corner untouched (meets the window edges)
    for (uint32_t x = 1; x < w / 3; ++x) CHECK(alpha(x, 5) >= alpha(x - 1, 5));
}
