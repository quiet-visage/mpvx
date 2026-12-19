#pragma once

// Media metadata for the glass library UI (docs/glass-visual-language-ui-spec.md §6, §9, §10):
// title distillation, codec / resolution labels and ambient color.
// Pure functions with no Slint or mpv dependency, so they are unit-testable and safe on any thread.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace mpvx {

// Extension (with its dot, at most 8 bytes) packed into an integer, ASCII-lowercased; 0 if longer.
[[nodiscard]] constexpr uint64_t pack_ext_lower(std::string_view ext) noexcept {
    if (ext.empty() || ext.size() > 8) {
        return 0;
    }
    uint64_t packed = 0;
    for (size_t i = 0; i < ext.size(); ++i) {
        auto c = static_cast<unsigned char>(ext[i]);
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<unsigned char>(c | 0x20);
        }
        packed |= (static_cast<uint64_t>(c) << (i * 8));
    }
    return packed;
}

[[nodiscard]] constexpr bool is_supported_video_extension(std::string_view filename) noexcept {
    const auto dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return false;
    }
    switch (pack_ext_lower(filename.substr(dot))) {
        case pack_ext_lower(".mp4"):
        case pack_ext_lower(".mkv"):
        case pack_ext_lower(".webm"):
        case pack_ext_lower(".mov"):
        case pack_ext_lower(".avi"):
        case pack_ext_lower(".m4v"):
        case pack_ext_lower(".ts"):
        case pack_ext_lower(".flv"):
        case pack_ext_lower(".wmv"):
            return true;
        default:
            return false;
    }
}

enum class VideoCodec : uint8_t {
    Unknown = 0,
    H264,
    Hevc,
    Av1,
    Vp9,
    Vp8,
    Mpeg4,
    Mpeg2,
    ProRes,
    Vc1,
    Theora,
};

// Codec in MediaIndexRecord::flags bits 8..15 (bit 0 stays "thumbnail on disk"). Old records
// hold 0 there, which reads as Unknown, so the index format version is unchanged.
inline constexpr uint32_t kIndexCodecShift = 8;
inline constexpr uint32_t kIndexCodecMask = 0xFFu << kIndexCodecShift;
[[nodiscard]] constexpr VideoCodec codec_from_index_flags(uint32_t flags) noexcept {
    return static_cast<VideoCodec>((flags & kIndexCodecMask) >> kIndexCodecShift);
}
[[nodiscard]] constexpr uint32_t with_codec_flags(uint32_t flags, VideoCodec c) noexcept {
    return (flags & ~kIndexCodecMask) | (static_cast<uint32_t>(c) << kIndexCodecShift);
}

// ISOBMFF sample-entry fourcc (big-endian packed, e.g. 'hvc1').
[[nodiscard]] VideoCodec codec_from_fourcc(uint32_t fourcc) noexcept;
// Matroska CodecID, e.g. "V_MPEGH/ISO/HEVC".
[[nodiscard]] VideoCodec codec_from_mkv_codec_id(std::string_view id) noexcept;
// mpv track-list "codec" ("hevc", "h264") or a filename token ("x265", "AVC").
[[nodiscard]] VideoCodec codec_from_name(std::string_view name) noexcept;
// Badge text: "HEVC", "H.264", "AV1"; "" for Unknown.
[[nodiscard]] std::string_view codec_label(VideoCodec c) noexcept;
// Badge text from pixel size: "8K", "4K", "1440p", "1080p", "720p", "SD"; "" when unknown.
// Uses max(short side, long side * 9 / 16): ultrawide keeps its class (3840×1600 → 4K) and
// portrait video is classed by its short side (1080×1920 → 1080p).
[[nodiscard]] std::string_view resolution_label(uint32_t width, uint32_t height) noexcept;

// Title distillation (§10.3). Raw filename in, clean parts out.
struct ParsedTitle {
    std::string show;             // "The Expanse"
    std::string episode_label;    // "S02E05", "E12", or ""
    std::string episode_title;    // "Home", or ""
    int year = 0;                 // 2024, or 0
    std::string resolution_hint;  // from tokens like "2160p" → "4K"; "" if none
    VideoCodec codec_hint = VideoCodec::Unknown;  // from tokens like "x265"
};
[[nodiscard]] ParsedTitle parse_media_title(std::string_view filename);
// The hero episode line: "S02E05 · Home", "E12", or "".
[[nodiscard]] std::string episode_line(const ParsedTitle& t);

// Ambient color (§6.1), packed R | G<<8 | B<<16 | state<<24.
inline constexpr uint32_t kAmbientNotComputed = 0;
inline constexpr uint32_t kAmbientNeutral = 1;
inline constexpr uint32_t kAmbientValid = 2;
[[nodiscard]] constexpr uint32_t ambient_state(uint32_t packed) noexcept { return packed >> 24; }
// `rgba` is straight-alpha RGBA8, `stride_px` pixels per row.
[[nodiscard]] uint32_t compute_ambient_rgba(const uint8_t* rgba, uint32_t width, uint32_t height,
                                            std::size_t stride_px) noexcept;

// Spatial ambient bleed (YouTube-style, glass spec §6): the frame's color map, box-downsampled
// to 32×18, blurred with a two-pass separable Gaussian, and lifted in OKLab (L clamped to
// [0.32, 0.65], chroma ×1.4) so dark scenes still cast a rich glow. The 32×18 grid is then
// upsampled bilinearly to 128×72 and blurred once more, so the GPU magnifies a smooth field
// instead of visible cells. `out` receives kBleedWidth × kBleedHeight RGBA8.
inline constexpr uint32_t kBleedGridWidth = 32;
inline constexpr uint32_t kBleedGridHeight = 18;
inline constexpr uint32_t kBleedWidth = 128;
inline constexpr uint32_t kBleedHeight = 72;
void compute_bleed(const uint8_t* rgba, uint32_t width, uint32_t height, std::size_t stride_px,
                   uint8_t* out) noexcept;

// Multiplies alpha by smoothstep ramps on the chosen edges (fractions of width / height).
void apply_edge_feather(uint8_t* rgba, uint32_t width, uint32_t height, std::size_t stride_px,
                        float left, float right, float top, float bottom) noexcept;

} // namespace mpvx
